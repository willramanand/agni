#include "cache/stdlib_cache.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "cache/digest_bytes.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/snapshot_store.h"
#include "cache/stdlib_count.h"
#include "cache/stdlib_files.h"
#include "cache/stdlib_summaries.h"
#include "cache/summary_format.h"
#include "cache/summary_reach.h"
#include "cache/summary_records.h"
#include "codegen/reachability.hpp"
#include "daemon/metadata_cache.h"
#include "hash.hpp"
#include "model/program.h"
#include "platform/environment.h"
#include "platform/files.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep

#include <cstdlib>
#include <memory>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crux {
namespace fs = std::filesystem;

using cache_internal::digest_bytes;
using cache_internal::parse_u64;
using stdlib_internal::read_regular_file_bounded;
using stdlib_internal::touch_mtime_best_effort;
using stdlib_internal::write_and_publish_best_effort;

namespace {
bool ascii_iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    const auto ca = static_cast<unsigned char>(a[i]);
    const auto cb = static_cast<unsigned char>(b[i]);
    const auto la = (ca >= 'A' && ca <= 'Z')
                        ? static_cast<unsigned char>(ca - 'A' + 'a')
                        : ca;
    const auto lb = (cb >= 'A' && cb <= 'Z')
                        ? static_cast<unsigned char>(cb - 'A' + 'a')
                        : cb;
    if (la != lb) {
      return false;
    }
  }
  return true;
}

std::optional<fs::path> env_path(const char* name) {
#ifdef _WIN32
  const std::wstring wide(name, name + std::strlen(name));
  wchar_t* value = nullptr;
  size_t size = 0;
  if (_wdupenv_s(&value, &size, wide.c_str()) != 0) {
    return std::nullopt;
  }
  std::unique_ptr<wchar_t, decltype(&std::free)> storage(value, &std::free);
  return value && *value ? std::optional<fs::path>(fs::path(value))
                         : std::nullopt;
#else
  const auto value = EnvironmentValue(name);
  return value && !value->empty() ? std::optional<fs::path>(fs::path(*value))
                                  : std::nullopt;
#endif
}

std::string format_reach_map(const Digest& secret, const SummaryReachMap& map) {
  std::vector<std::string> unit_keys;
  unit_keys.reserve(map.units.size());
  for (const auto& [k, _] : map.units) {
    if (k.size() == hash_size) {
      unit_keys.push_back(k);
    }
  }
  std::sort(unit_keys.begin(), unit_keys.end());
  std::string body;
  for (const auto& k : unit_keys) {
    Digest pred{};
    std::memcpy(pred.data(), k.data(), hash_size);
    const auto& fn_map = map.units.at(k);
    std::vector<const SummaryFunctionReach*> entries;
    entries.reserve(fn_map.size());
    for (const auto& [_, fn_reach] : fn_map) {
      entries.push_back(&fn_reach);
    }
    std::sort(entries.begin(), entries.end(),
              [](const SummaryFunctionReach* a, const SummaryFunctionReach* b) {
                return a->link_name < b->link_name;
              });
    body +=
        "unit " + to_hex(pred) + ' ' + std::to_string(entries.size()) + '\n';
    for (const auto* e : entries) {
      body += "fn " + std::to_string(e->link_name.size()) + ':' + e->link_name +
              ' ' + std::to_string(e->callees.size()) + ' ' +
              std::to_string(e->nominal_types.size()) + '\n';
      for (const auto& c : e->callees) {
        body += "c " + std::to_string(c.size()) + ':' + c + '\n';
      }
      for (const auto& t : e->nominal_types) {
        body += "t " + std::to_string(t.size()) + ':' + t + '\n';
      }
    }
  }
  Hasher h(secret);
  h.update("crux-summary-reach-mac-1\n").update(body);
  return std::string("crux-summary-reach-1\nmac ") + to_hex(h.digest()) + '\n' +
         body;
}

// Best-effort cross-process exclusive advisory lock file (non-blocking or short
// bounded retry).
class StdCacheLock {
 public:
  StdCacheLock(const fs::path& lock_file, unsigned retry_ms) {
    std::error_code ec;
    if (lock_file.has_parent_path()) {
      fs::create_directories(lock_file.parent_path(), ec);
      if (ec) {
        return;
      }
    }
#ifdef _WIN32
    handle_ = CreateFileW(
        lock_file.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
      return;
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(handle_, FileAttributeTagInfo, &tag,
                                      sizeof tag) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
         IsReparseTagNameSurrogate(tag.ReparseTag))) {
      CloseHandle(handle_);
      handle_ = INVALID_HANDLE_VALUE;
      return;
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(retry_ms);
    for (;;) {
      OVERLAPPED ov{};
      if (LockFileEx(handle_,
                     LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1,
                     0, &ov)) {
        locked_ = true;
        return;
      }
      if (retry_ms == 0 || std::chrono::steady_clock::now() >= deadline) {
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#else
    fd_ = ::open(lock_file.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC,
                 0600);
    if (fd_ < 0) {
      return;
    }
    struct stat st{};
    if (::fstat(fd_, &st) != 0 || !S_ISREG(st.st_mode)) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(retry_ms);
    for (;;) {
      if (::flock(fd_, LOCK_EX | LOCK_NB) == 0) {
        locked_ = true;
        return;
      }
      if (retry_ms == 0 || std::chrono::steady_clock::now() >= deadline) {
        ::close(fd_);
        fd_ = -1;
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#endif
  }
  StdCacheLock(const StdCacheLock&) = delete;
  StdCacheLock& operator=(const StdCacheLock&) = delete;
  ~StdCacheLock() {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE) {
      if (locked_) {
        OVERLAPPED ov{};
        UnlockFileEx(handle_, 0, 1, 0, &ov);
      }
      CloseHandle(handle_);
    }
#else
    if (fd_ >= 0) {
      if (locked_) {
        (void)::flock(fd_, LOCK_UN);
      }
      ::close(fd_);
    }
#endif
  }
  [[nodiscard]] bool locked() const { return locked_; }

 private:
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
  bool locked_ = false;
};
}  // namespace

uint64_t resolve_stdlib_cache_max_bytes() {
  if (const auto raw = AgniEnv("STD_CACHE_MAX_MIB"); raw && !raw->empty()) {
    if (*raw == "0") {
      return 0;
    }
    if (const auto mib = parse_u64(*raw, uint64_t{1} << 20); mib && *mib > 0) {
      return *mib << 20U;
    }
  }
  return std_cache_default_max_bytes;
}

std::optional<fs::path> resolve_stdlib_cache_dir(bool no_incremental,
                                                 bool verify_incremental) {
  if (no_incremental || verify_incremental ||
      EnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL") ==
          std::optional<std::string>("1")) {
    return std::nullopt;
  }
  if (const auto raw = AgniEnv("STD_CACHE"); raw && !raw->empty()) {
    if (ascii_iequals(*raw, "off") || *raw == "0" ||
        ascii_iequals(*raw, "false")) {
      return std::nullopt;
    }
    // Prefer wide path on Windows for non-ASCII paths.
    const auto configured = env_path("AGNI_STD_CACHE");
    const fs::path chosen = configured ? *configured : fs::path(*raw);
    std::error_code ec;
    const auto abs = fs::absolute(chosen, ec);
    if (ec || abs.empty()) {
      return std::nullopt;
    }
    return abs.lexically_normal();
  }
#ifdef _WIN32
  if (const auto local = env_path("LOCALAPPDATA");
      local && local->is_absolute()) {
    return (*local / "agni" / "std-cache").lexically_normal();
  }
  return std::nullopt;
#else
  if (const auto xdg = env_path("XDG_CACHE_HOME"); xdg && xdg->is_absolute()) {
    return (*xdg / "agni" / "std-cache").lexically_normal();
  }
  if (const auto home = env_path("HOME"); home && home->is_absolute()) {
    return (*home / ".cache" / "agni" / "std-cache").lexically_normal();
  }
  return std::nullopt;
#endif
}

StdlibCache::StdlibCache(std::optional<fs::path> root, const Digest& secret)
    : secret_(secret) {
  if (!root || root->empty()) {
    return;
  }
  root_ = root->lexically_normal();
  if (!root_.has_filename() && root_.has_relative_path()) {
    root_ = root_.parent_path();
  }
  enabled_ = !root_.empty();
}

Digest StdlibCache::object_key(const Digest& secret, const Digest& cgu_key) {
  Hasher h(secret);
  h.update("crux-std-obj-key-1\n").update(cgu_key.data(), cgu_key.size());
  return h.digest();
}

Digest StdlibCache::summary_context_key(const Digest& secret,
                                        std::string_view std_context) {
  Hasher h(secret);
  h.update("crux-std-summary-ctx-1\n").update(std_context);
  return h.digest();
}

bool StdlibCache::check_dir_safe(const fs::path& leaf) const {
  if (!enabled_) {
    return false;
  }
  try {
    if (root_.is_relative()) {
      RequireNoLinks({}, root_ / leaf, "stdlib cache");
    } else if (root_.has_relative_path()) {
      RequireNoLinks(root_.parent_path(), root_.filename() / leaf,
                     "stdlib cache");
    } else {
      RequireNoLinks(root_, leaf, "stdlib cache");
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

fs::path StdlibCache::object_path(const Digest& cgu_key) const {
  const std::string hex = to_hex(object_key(secret_, cgu_key));
  return root_ / "obj" / hex.substr(0, 2) / (hex + ".obj");
}

fs::path StdlibCache::object_meta_path(const Digest& cgu_key) const {
  const std::string hex = to_hex(object_key(secret_, cgu_key));
  return root_ / "obj" / hex.substr(0, 2) / (hex + ".sha");
}

fs::path StdlibCache::callees_path(const Digest& base_key) const {
  const std::string hex = to_hex(object_key(secret_, base_key));
  return root_ / "copy" / hex.substr(0, 2) / (hex + ".callees");
}

fs::path StdlibCache::summary_path(const Digest& ctx_key) const {
  return root_ / "summary" / (to_hex(ctx_key) + ".sum");
}

fs::path StdlibCache::reach_path(const Digest& ctx_key) const {
  return root_ / "summary" / (to_hex(ctx_key) + ".reach");
}

fs::path StdlibCache::snapshot_path(const Digest& ctx_key) const {
  return root_ / "snapshot" / (to_hex(ctx_key) + ".cxmod");
}

std::optional<SummaryFile> StdlibCache::load_summaries(
    const Digest& ctx_key) const {
  if (!enabled_) {
    return std::nullopt;
  }
  try {
    if (!check_dir_safe("summary")) {
      return std::nullopt;
    }
    const fs::path file = summary_path(ctx_key);
    if (auto cached = daemon_lookup_summary_file(file, secret_)) {
      return cached;
    }
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec) {
      return std::nullopt;
    }
    const auto read = ReadBounded(file, std_cache_max_summary_bytes);
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    auto parsed =
        parse_summaries(secret_, read.text, std_cache_max_summary_bytes);
    if (parsed) {
      touch_mtime_best_effort(file);
      daemon_store_summary_file(file, secret_, *parsed);
    }
    return parsed;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<SummaryReachMap> StdlibCache::load_reach(
    const Digest& ctx_key) const {
  if (!enabled_) {
    return std::nullopt;
  }
  try {
    if (!check_dir_safe("summary")) {
      return std::nullopt;
    }
    const fs::path file = reach_path(ctx_key);
    if (auto cached = daemon_lookup_summary_reach(file, secret_)) {
      return cached;
    }
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec) {
      return std::nullopt;
    }
    const auto read = ReadBounded(file, std_cache_max_summary_bytes);
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    auto parsed =
        ParseSummaryReach(secret_, read.text, std_cache_max_summary_bytes);
    if (parsed) {
      touch_mtime_best_effort(file);
      daemon_store_summary_reach(file, secret_, *parsed);
    }
    return parsed;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

void StdlibCache::publish_summaries(
    const Digest& ctx_key, const SummaryFile& fresh_std_units,
    const SummaryReachMap& fresh_std_reach) const {
  if (!enabled_ || fresh_std_units.units.empty()) {
    return;
  }
  try {
    if (!check_dir_safe("summary")) {
      return;
    }
    bool updated = false;
    {
      // Serialize concurrent load-merge-write across parallel `tests/*.agni`
      // builds so they never drop each other's newly published stdlib unit
      // summaries.
      const StdCacheLock merge_lock(root_ / "summary" / "merge.lock", 250);
      if (!merge_lock.locked()) {
        return;
      }
      SummaryFile merged;
      std::unordered_set<std::string> seen_predict, seen_source;
      for (const auto& u : fresh_std_units.units) {
        if (merged.units.size() >= std_cache_max_summary_units) {
          break;
        }
        const std::string p = digest_bytes(u.predict);
        const std::string s = digest_bytes(u.source);
        if (seen_predict.insert(p).second && seen_source.insert(s).second) {
          merged.units.push_back(u);
        }
      }
      if (auto existing = load_summaries(ctx_key)) {
        for (const auto& u : existing->units) {
          if (merged.units.size() >= std_cache_max_summary_units) {
            break;
          }
          const std::string p = digest_bytes(u.predict);
          const std::string s = digest_bytes(u.source);
          if (!seen_predict.contains(p) && !seen_source.contains(s)) {
            seen_predict.insert(p);
            seen_source.insert(s);
            merged.units.push_back(u);
          }
        }
      }
      std::sort(merged.units.begin(), merged.units.end(),
                [](const UnitSummary& a, const UnitSummary& b) {
                  return a.predict < b.predict;
                });

      SummaryReachMap merged_reach;
      if (auto existing_reach = load_reach(ctx_key)) {
        for (auto& [k, v] : existing_reach->units) {
          if (seen_predict.contains(k)) {
            merged_reach.units.emplace(k, std::move(v));
          }
        }
      }
      for (const auto& [k, v] : fresh_std_reach.units) {
        if (seen_predict.contains(k)) {
          merged_reach.units[k] = v;
        }
      }

      const std::string sum_text = format_summaries(secret_, merged);
      const std::string reach_text = format_reach_map(secret_, merged_reach);
      if (sum_text.size() > std_cache_max_summary_bytes ||
          reach_text.size() > std_cache_max_summary_bytes) {
        return;
      }
      // Write reach before summary so a reader seeing a summary always finds
      // its reach entries.
      const fs::path rpath = reach_path(ctx_key);
      std::error_code ec;
      bool reach_same = false;
      if (fs::is_regular_file(fs::symlink_status(rpath, ec)) && !ec) {
        const auto cur_reach = ReadBounded(rpath, reach_text.size() + 1);
        reach_same = cur_reach.status == BoundedRead::kOk &&
                     cur_reach.text == reach_text;
      }
      if (!reach_same) {
        updated = write_and_publish_best_effort(rpath, reach_text) || updated;
      }
      const fs::path spath = summary_path(ctx_key);
      bool sum_same = false;
      if (fs::is_regular_file(fs::symlink_status(spath, ec)) && !ec) {
        const auto cur_sum = ReadBounded(spath, sum_text.size() + 1);
        sum_same =
            cur_sum.status == BoundedRead::kOk && cur_sum.text == sum_text;
      }
      if (!sum_same) {
        updated = write_and_publish_best_effort(spath, sum_text) || updated;
      }
      daemon_store_summary_reach(rpath, secret_, merged_reach);
      daemon_store_summary_file(spath, secret_, merged);
    }
    // Run GC trim outside `merge_lock` so sibling processes' summary merges do
    // not stall on a cache directory scan.
    if (updated) {
      maybe_trim();
    }
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch):
                                     // best-effort summary publish
                                     // Best effort.
  }
}

std::optional<StdSnapshot> StdlibCache::load_snapshot(
    const Digest& ctx_key, const Digest& expected_context_digest) const {
  if (!enabled_) {
    return std::nullopt;
  }
  try {
    if (!check_dir_safe("snapshot")) {
      return std::nullopt;
    }
    const fs::path file = snapshot_path(ctx_key);
    auto bytes = read_regular_file_bounded(file, std_snapshot_max_bytes);
    if (!bytes) {
      return std::nullopt;
    }
    auto parsed = parse_std_snapshot(secret_, expected_context_digest,
                                     std::move(*bytes), std_snapshot_max_bytes);
    if (parsed) {
      touch_mtime_best_effort(file);
    }
    return parsed;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

void StdlibCache::publish_snapshot(const Digest& ctx_key,
                                   const Digest& context_digest,
                                   const Program& program,
                                   const fs::path& std_root) const {
  if (!enabled_) {
    return;
  }
  try {
    if (!check_dir_safe("snapshot")) {
      return;
    }
    bool updated = false;
    {
      const StdCacheLock merge_lock(root_ / "snapshot" / "merge.lock", 250);
      if (!merge_lock.locked()) {
        return;
      }
      const auto existing = load_snapshot(ctx_key, context_digest);
      const auto encoded =
          serialize_std_snapshot(secret_, context_digest, program, std_root,
                                 existing ? &*existing : nullptr);
      if (!encoded || encoded->size() > std_snapshot_max_bytes) {
        return;
      }
      const fs::path spath = snapshot_path(ctx_key);
      updated = write_and_publish_best_effort(spath, *encoded);
    }
    if (updated) {
      maybe_trim();
    }
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch):
                                     // best-effort snapshot publish
                                     // Best effort.
  }
}

void StdlibCache::trim_to_budget(uint64_t max_bytes) const {
  if (!enabled_ || max_bytes == 0) {
    return;
  }
  trim_impl(max_bytes, 250);
}

void StdlibCache::maybe_trim() const {
  const uint64_t budget = resolve_stdlib_cache_max_bytes();
  if (!enabled_ || budget == 0) {
    return;
  }
  try {
    // Throttle automatic trims to at most once per 60s under production budgets
    // (>= 16 MiB) so normal builds pay zero directory-scan cost; small explicit
    // test budgets trim right away.
    if (budget >= (uint64_t{16} << 20)) {
      std::error_code ec;
      const fs::path stamp = root_ / "gc.stamp";
      if (fs::is_regular_file(fs::symlink_status(stamp, ec)) && !ec) {
        const auto mt = fs::last_write_time(stamp, ec);
        if (!ec) {
          const auto now = fs::file_time_type::clock::now();
          if (mt > now) {
            // Clock stepped backward: reset future stamp instead of scanning
            // every call.
            touch_mtime_best_effort(stamp);
            return;
          }
          if (now - mt < std::chrono::seconds(60)) {
            return;
          }
        }
      }
    }
    trim_impl(budget, 0);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch):
                                     // best-effort cache trim
                                     // Best effort.
  }
}

void StdlibCache::trim_impl(uint64_t max_bytes, unsigned lock_wait_ms) const {
  if (!enabled_ || max_bytes == 0) {
    return;
  }
  try {
    if (!check_dir_safe("obj") || !check_dir_safe("copy") ||
        !check_dir_safe("summary") || !check_dir_safe("snapshot")) {
      return;
    }
    const StdCacheLock gc_lock(root_ / "gc.lock", lock_wait_ms);
    if (!gc_lock.locked()) {
      return;
    }
    struct CacheEntry {
      std::string key;
      fs::file_time_type mtime = fs::file_time_type::min();
      std::vector<std::pair<fs::path, uint64_t>> files;
    };
    std::unordered_map<std::string, CacheEntry> groups;
    uint64_t total_bytes = 0;
    const auto now = fs::file_time_type::clock::now();
    auto scan_file = [&](const fs::path& file, const std::string& group_key) {
      std::error_code ec;
      const auto st = fs::symlink_status(file, ec);
      if (ec || !fs::is_regular_file(st)) {
        return;
      }
      const auto fname = file.filename().string();
      if (fname == "merge.lock" || fname == "gc.lock" || fname == "gc.stamp") {
        return;
      }
      const auto mt = fs::last_write_time(file, ec);
      if (ec) {
        return;
      }
      // Skip in-flight temp files unless abandoned for > 5 minutes.
      if (!fname.empty() && fname[0] == '.') {
        if (now - mt > std::chrono::minutes(5)) {
          fs::remove(file, ec);
        }
        return;
      }
      const uint64_t sz = fs::file_size(file, ec);
      if (ec) {
        return;
      }
      auto& g = groups[group_key];
      if (g.key.empty()) {
        g.key = group_key;
      }
      if (mt > g.mtime) {
        g.mtime = mt;
      }
      g.files.emplace_back(file, sz);
      total_bytes += sz;
    };
    std::error_code ec;
    for (const char* sharded : {"obj", "copy"}) {
      const fs::path top = root_ / sharded;
      if (!fs::is_directory(fs::symlink_status(top, ec)) || ec) {
        continue;
      }
      for (const auto& shard_entry : fs::directory_iterator(top, ec)) {
        if (ec) {
          break;
        }
        if (!fs::is_directory(fs::symlink_status(shard_entry.path(), ec)) ||
            ec) {
          continue;
        }
        const std::string shard_name = shard_entry.path().filename().string();
        for (const auto& f : fs::directory_iterator(shard_entry.path(), ec)) {
          if (ec) {
            break;
          }
          const std::string key = std::string(sharded) + "/" + shard_name +
                                  "/" + f.path().stem().string();
          scan_file(f.path(), key);
        }
      }
    }
    const fs::path sum_dir = root_ / "summary";
    if (fs::is_directory(fs::symlink_status(sum_dir, ec)) && !ec) {
      for (const auto& f : fs::directory_iterator(sum_dir, ec)) {
        if (ec) {
          break;
        }
        scan_file(f.path(), "summary/" + f.path().stem().string());
      }
    }
    const fs::path snap_dir = root_ / "snapshot";
    if (fs::is_directory(fs::symlink_status(snap_dir, ec)) && !ec) {
      for (const auto& f : fs::directory_iterator(snap_dir, ec)) {
        if (ec) {
          break;
        }
        scan_file(f.path(), "snapshot/" + f.path().stem().string());
      }
    }
    if (total_bytes > max_bytes) {
      std::vector<CacheEntry*> ordered;
      ordered.reserve(groups.size());
      for (auto& [_, entry] : groups) {
        ordered.push_back(&entry);
      }
      std::sort(ordered.begin(), ordered.end(),
                [](const CacheEntry* a, const CacheEntry* b) {
                  if (a->mtime != b->mtime) {
                    return a->mtime < b->mtime;
                  }
                  return a->key < b->key;
                });
      for (const CacheEntry* entry : ordered) {
        if (total_bytes <= max_bytes) {
          break;
        }
        for (const auto& [f, f_sz] : entry->files) {
          ec.clear();
          const bool removed = fs::remove(f, ec);
          if (!ec && removed) {
            total_bytes = total_bytes > f_sz ? total_bytes - f_sz : 0;
          }
        }
      }
    }
    // Record last GC time in `gc.stamp` (best effort).
    const fs::path stamp = root_ / "gc.stamp";
    if (fs::is_regular_file(fs::symlink_status(stamp, ec)) && !ec) {
      touch_mtime_best_effort(stamp);
    } else {
      (void)write_and_publish_best_effort(stamp, "1\n");
    }
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch):
                                     // best-effort gc stamp
                                     // Best effort.
  }
}

}  // namespace crux
