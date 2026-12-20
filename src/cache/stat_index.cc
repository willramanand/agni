#include "cache/stat_index.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "cache/product_stream.h"
#include "cache/products.h"
#include "cache/record_fields.h"
#include "daemon/metadata_cache.h"
#include "hash.hpp"
#include "platform/environment.h"
#include "platform/file_stat.h"
#include "platform/files.h"
#include "source/filesystem_probe.h"

#ifdef _WIN32
#include <process.h>

#include <thread>
#else
#include <unistd.h>
#endif

namespace crux {

namespace fs = std::filesystem;

using cache_internal::hex_size;
using cache_internal::parse_hex;
using cache_internal::stream_file;

bool MatchesCachedProduct(const Digest& secret, StatIndex* stat_index,
                          const fs::path& path, std::uint64_t limit,
                          const FileDigest& expected) {
  const auto actual = stat_index ? stat_index->product_digest_of(path, limit)
                                 : file_product_digest(secret, path, limit);
  return actual && actual->size == expected.size &&
         DigestEqual(actual->digest, expected.digest);
}

namespace {
constexpr std::string_view stat_index_header = "crux-stat-index-2\n";
constexpr std::string_view stat_index_mac_domain = "crux-stat-index-mac-2\n";

Digest stat_index_mac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.update(stat_index_mac_domain).update(body);
  return hasher.digest();
}

std::optional<uint64_t> parse_u64_strict(std::string_view text) {
  if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
    return std::nullopt;
  }
  uint64_t value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

std::optional<int64_t> parse_i64_strict(std::string_view text) {
  if (text.empty() || text.size() > 20) {
    return std::nullopt;
  }
  const bool neg = text[0] == '-';
  const std::string_view digits = neg ? text.substr(1) : text;
  if (digits.empty() || (digits.size() > 1 && digits[0] == '0') ||
      (neg && digits == "0")) {
    return std::nullopt;
  }
  int64_t value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

int64_t wall_now_ns() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

bool stat_is_clean(const FileStatMeta& st, int64_t now_ns) {
  if (st.file_id_lo == 0 && st.file_id_hi == 0) {
    return false;
  }
  const int64_t newest_ns = std::max(st.mtime_ns, st.ctime_ns);
  if (st.mtime_ns <= 0 || newest_ns <= 0 || newest_ns > now_ns) {
    return false;
  }
  return (now_ns - newest_ns) >= stat_index_racily_clean_ns;
}

std::optional<std::string_view> stat_next_line(std::string_view& bytes) {
  const auto end = bytes.find('\n');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto line = bytes.substr(0, end);
  bytes.remove_prefix(end + 1);
  return line;
}

std::optional<std::string_view> stat_next_word(std::string_view& line) {
  const auto end = line.find(' ');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto token = line.substr(0, end);
  line.remove_prefix(end + 1);
  return token;
}
}  // namespace

bool stat_index_bypassed() {
  return EnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL") ==
             std::optional<std::string>("1") ||
         EnvironmentValue("AGNI_INTERNAL_NO_STAT_CACHE") ==
             std::optional<std::string>("1");
}

std::optional<std::string> format_stat_index(
    const Digest& secret, const std::vector<StatIndexEntry>& entries,
    size_t max_bytes) {
  const size_t limit = std::min(max_bytes, stat_index_max_bytes);
  if (entries.size() > stat_index_entry_limit) {
    return std::nullopt;
  }
  std::string body = "count " + std::to_string(entries.size()) + '\n';
  for (const auto& entry : entries) {
    if (entry.path.empty() || entry.path.find('\n') != std::string::npos) {
      return std::nullopt;
    }
    body += "e " + std::to_string(entry.stat.dev) + ' ' +
            std::to_string(entry.stat.file_id_lo) + ' ' +
            std::to_string(entry.stat.file_id_hi) + ' ' +
            std::to_string(entry.stat.size) + ' ' +
            std::to_string(entry.stat.mtime_ns) + ' ' +
            std::to_string(entry.stat.ctime_ns) + ' ' +
            to_hex(entry.blake3_digest) + ' ' + to_hex(entry.product_digest) +
            ' ' + std::to_string(entry.path.size()) + ':' + entry.path + '\n';
    if (stat_index_header.size() + 4 + hex_size + 1 + body.size() > limit) {
      return std::nullopt;
    }
  }
  std::string text = std::string(stat_index_header) + "mac " +
                     to_hex(stat_index_mac(secret, body)) + '\n' + body;
  if (text.size() > limit) {
    return std::nullopt;
  }
  return text;
}

std::optional<std::vector<StatIndexEntry>> parse_stat_index(
    const Digest& secret, std::string_view bytes, size_t max_bytes) {
  const size_t limit = std::min(max_bytes, stat_index_max_bytes);
  if (bytes.size() > limit || !bytes.starts_with(stat_index_header)) {
    return std::nullopt;
  }
  bytes.remove_prefix(stat_index_header.size());
  constexpr std::string_view mac_tag = "mac ";
  if (bytes.size() < mac_tag.size() + hex_size + 1 ||
      !bytes.starts_with(mac_tag) || bytes[mac_tag.size() + hex_size] != '\n') {
    return std::nullopt;
  }
  const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_tag.size() + hex_size + 1);
  if (!DigestEqual(*recorded, stat_index_mac(secret, bytes))) {
    return std::nullopt;
  }
  const auto count_line = stat_next_line(bytes);
  if (!count_line || !count_line->starts_with("count ")) {
    return std::nullopt;
  }
  const auto count = parse_u64_strict(count_line->substr(6));
  // Minimum entry line is "e 0 0 0 0 0 0 <64hex> <64hex> 1:a\n" = 148 bytes.
  constexpr size_t min_entry_bytes = 148;
  if (!count || *count > stat_index_entry_limit ||
      *count > bytes.size() / min_entry_bytes) {
    return std::nullopt;
  }
  std::vector<StatIndexEntry> out;
  out.reserve(static_cast<size_t>(*count));
  std::unordered_set<std::string> seen;
  seen.reserve(static_cast<size_t>(*count));
  for (uint64_t i = 0; i < *count; ++i) {
    auto line = stat_next_line(bytes);
    if (!line || !line->starts_with("e ")) {
      return std::nullopt;
    }
    line->remove_prefix(2);
    const auto dev_s = stat_next_word(*line);
    const auto id_lo_s = stat_next_word(*line);
    const auto id_hi_s = stat_next_word(*line);
    const auto size_s = stat_next_word(*line);
    const auto mtime_s = stat_next_word(*line);
    const auto ctime_s = stat_next_word(*line);
    const auto raw_s = stat_next_word(*line);
    const auto prod_s = stat_next_word(*line);
    if (!dev_s || !id_lo_s || !id_hi_s || !size_s || !mtime_s || !ctime_s ||
        !raw_s || !prod_s) {
      return std::nullopt;
    }
    const auto dev = parse_u64_strict(*dev_s);
    const auto id_lo = parse_u64_strict(*id_lo_s);
    const auto id_hi = parse_u64_strict(*id_hi_s);
    const auto size = parse_u64_strict(*size_s);
    const auto mtime = parse_i64_strict(*mtime_s);
    const auto ctime = parse_i64_strict(*ctime_s);
    const auto raw = parse_hex(*raw_s);
    const auto prod = parse_hex(*prod_s);
    const auto colon = line->find(':');
    if (!dev || !id_lo || !id_hi || !size || !mtime || !ctime || !raw ||
        !prod || colon == std::string_view::npos) {
      return std::nullopt;
    }
    const auto path_len = parse_u64_strict(line->substr(0, colon));
    if (!path_len || *path_len == 0 || *path_len != line->size() - colon - 1) {
      return std::nullopt;
    }
    std::string path(line->substr(colon + 1));
    if (!seen.insert(path).second) {
      return std::nullopt;
    }
    out.push_back(StatIndexEntry{std::move(path),
                                 {*dev, *id_lo, *id_hi, *size, *mtime, *ctime},
                                 *raw,
                                 *prod});
  }
  if (!bytes.empty()) {
    return std::nullopt;
  }
  return out;
}

StatIndex::StatIndex(const Digest& secret, fs::path file, bool bypass)
    : secret_(secret),
      file_(std::move(file)),
      bypass_(bypass || stat_index_bypassed()) {
  if (bypass_ || file_.empty()) {
    return;
  }
  if (daemon_lookup_stat_index(file_, secret_, entries_)) {
    return;
  }
  try {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(file_, ec)) || ec) {
      return;
    }
    const auto read = ReadBounded(file_, stat_index_max_bytes);
    if (read.status != BoundedRead::kOk) {
      return;
    }
    if (auto parsed =
            parse_stat_index(secret_, read.text, stat_index_max_bytes)) {
      entries_.reserve(parsed->size());
      for (auto& entry : *parsed) {
        std::string key = entry.path;
        entries_.emplace(std::move(key), std::move(entry));
      }
      daemon_store_stat_index(file_, secret_, entries_);
    }
  } catch (const std::exception&) {
    entries_.clear();
  }
}

std::optional<StatIndex::DualResult> StatIndex::resolve(
    const fs::path& file, uint64_t limit, bool* hit, uint64_t* bytes_streamed) {
  if (hit) {
    *hit = false;
  }
  std::string key;
  std::optional<FileStatMeta> st_before;
  if (!bypass_) {
    st_before = QueryFileStat(file);
    if (st_before) {
      if (st_before->size > limit) {
        return std::nullopt;
      }
      const int64_t now_ns = wall_now_ns();
      if (stat_is_clean(*st_before, now_ns)) {
        key = ProbePathBytes(file.lexically_normal());
        const std::shared_lock<std::shared_mutex> lock(mu_);
        if (const auto found = entries_.find(key);
            found != entries_.end() && found->second.stat == *st_before) {
          if (hit) {
            *hit = true;
          }
          return DualResult{st_before->size, found->second.blake3_digest,
                            found->second.product_digest};
        }
      }
    }
  }
  Hasher raw;
  Hasher prod(secret_);
  prod.update("crux-file-1\n");
  const auto streamed = stream_file(raw, file, limit, &prod, bytes_streamed);
  if (!streamed || streamed->more) {
    return std::nullopt;
  }
  const Digest raw_digest = raw.digest();
  const Digest prod_digest = prod.digest();
  if (!bypass_ && st_before) {
    if (const auto st_after = QueryFileStat(file);
        st_after && *st_before == *st_after &&
        st_after->size == streamed->size &&
        stat_is_clean(*st_after, wall_now_ns())) {
      if (key.empty()) {
        key = ProbePathBytes(file.lexically_normal());
      }
      if (!key.empty() && key.find('\n') == std::string::npos) {
        const std::unique_lock<std::shared_mutex> lock(mu_);
        const auto existing = entries_.find(key);
        if (existing != entries_.end()) {
          existing->second.stat = *st_after;
          existing->second.blake3_digest = raw_digest;
          existing->second.product_digest = prod_digest;
          dirty_ = true;
        } else if (entries_.size() < stat_index_entry_limit) {
          entries_.emplace(
              key, StatIndexEntry{key, *st_after, raw_digest, prod_digest});
          dirty_ = true;
        }
      }
    }
  }
  return DualResult{streamed->size, raw_digest, prod_digest};
}

std::optional<FileDigest> StatIndex::product_digest_of(const fs::path& file,
                                                       uint64_t limit,
                                                       bool* hit,
                                                       uint64_t* streamed) {
  const auto got = resolve(file, limit, hit, streamed);
  if (!got) {
    return std::nullopt;
  }
  return FileDigest{got->product, got->size};
}

std::optional<FileDigest> StatIndex::cached_product_digest(
    const fs::path& file, uint64_t limit,
    std::optional<FileStatMeta>* observed_stat) const {
  if (observed_stat) {
    observed_stat->reset();
  }
  if (bypass_) {
    return std::nullopt;
  }
  const auto st = QueryFileStat(file);
  if (observed_stat) {
    *observed_stat = st;
  }
  if (!st || st->size > limit || !stat_is_clean(*st, wall_now_ns())) {
    return std::nullopt;
  }
  const std::string key = ProbePathBytes(file.lexically_normal());
  const std::shared_lock<std::shared_mutex> lock(mu_);
  const auto found = entries_.find(key);
  if (found == entries_.end() || !(found->second.stat == *st)) {
    return std::nullopt;
  }
  return FileDigest{found->second.product_digest, st->size};
}

void StatIndex::seed_if_clean(const fs::path& file,
                              const std::optional<FileStatMeta>& st_before,
                              std::string_view bytes,
                              const Digest& product_digest) {
  if (bypass_ || !st_before || st_before->size != bytes.size()) {
    return;
  }
  const auto st_after = QueryFileStat(file);
  if (!st_after || !(*st_before == *st_after) ||
      st_after->size != bytes.size() ||
      !stat_is_clean(*st_after, wall_now_ns())) {
    return;
  }
  const std::string key = ProbePathBytes(file.lexically_normal());
  if (key.empty() || key.find('\n') != std::string::npos) {
    return;
  }
  Hasher raw;
  raw.update(bytes);
  const Digest raw_digest = raw.digest();
  const std::unique_lock<std::shared_mutex> lock(mu_);
  const auto existing = entries_.find(key);
  if (existing != entries_.end()) {
    existing->second.stat = *st_after;
    existing->second.blake3_digest = raw_digest;
    existing->second.product_digest = product_digest;
    dirty_ = true;
  } else if (entries_.size() < stat_index_entry_limit) {
    entries_.emplace(
        key, StatIndexEntry{key, *st_after, raw_digest, product_digest});
    dirty_ = true;
  }
}

std::optional<std::string> StatIndex::raw_fingerprint_of(const fs::path& file,
                                                         uint64_t limit,
                                                         bool* hit) {
  const auto got = resolve(file, limit, hit);
  if (!got) {
    return std::nullopt;
  }
  return to_hex(got->raw);
}

void StatIndex::save() const {
  if (bypass_ || file_.empty()) {
    return;
  }
  std::vector<StatIndexEntry> snapshot;
  {
    const std::shared_lock<std::shared_mutex> lock(mu_);
    if (!dirty_ || entries_.empty()) {
      return;
    }
    snapshot.reserve(entries_.size());
    for (const auto& [_, entry] : entries_) {
      snapshot.push_back(entry);
    }
  }
  std::sort(snapshot.begin(), snapshot.end(),
            [](const StatIndexEntry& a, const StatIndexEntry& b) {
              return a.path < b.path;
            });
  try {
    // Trim from the end if the serialized form exceeds stat_index_max_bytes.
    std::optional<std::string> formatted = format_stat_index(secret_, snapshot);
    while (!formatted && !snapshot.empty()) {
      snapshot.resize(snapshot.size() * 3 / 4);
      formatted = format_stat_index(secret_, snapshot);
    }
    if (formatted) {
      std::error_code ec;
      fs::create_directories(file_.parent_path(), ec);
      if (!ec) {
        // Concurrent-writer-safe atomic publish via unique per-process/counter
        // temp file (never a shared `.staged` name that races across parallel
        // builds).
        static std::atomic<uint64_t> save_seq{0};
#ifdef _WIN32
        const auto pid = static_cast<unsigned long long>(_getpid());
#else
        const auto pid = static_cast<unsigned long long>(::getpid());
#endif
        const fs::path staged =
            file_.parent_path() /
            ("." + file_.filename().string() + ".tmp-" + std::to_string(pid) +
             "-" + std::to_string(++save_seq));
        StageFile(staged, *formatted, file_);
        bool published = false;
        for (int attempt = 0;; ++attempt) {
          fs::rename(staged, file_, ec);
          if (!ec) {
            published = true;
            break;
          }
          if (attempt == 5) {
            break;
          }
#ifdef _WIN32
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
#else
          break;
#endif
        }
        if (!published) {
          try {
            PublishFile(staged, file_);
            published = true;
          } catch (const std::exception&) {
            std::error_code ignored;
            fs::remove(staged, ignored);
          }
        }
        if (published) {
          const std::shared_lock<std::shared_mutex> lock(mu_);
          daemon_store_stat_index(file_, secret_, entries_);
        }
      }
    }
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch):
                                     // best-effort stat-index write
    // Best effort: never fail a build on stat-index write contention.
  }
}

size_t StatIndex::size() const {
  const std::shared_lock<std::shared_mutex> lock(mu_);
  return entries_.size();
}

}  // namespace crux
