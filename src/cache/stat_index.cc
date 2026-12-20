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
#include "base/file_metadata.h"
#include "base/hash.h"
#include "cache/product_stream.h"
#include "cache/products.h"
#include "cache/record_fields.h"
#include "daemon/metadata_cache.h"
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

using cache_internal::kHexSize;
using cache_internal::ParseHex;
using cache_internal::StreamFile;

bool MatchesCachedProduct(const Digest& secret, StatIndex* stat_index,
                          const fs::path& path, std::uint64_t limit,
                          const FileDigest& expected) {
  const auto actual = stat_index ? stat_index->ProductDigestOf(path, limit)
                                 : FileProductDigest(secret, path, limit);
  return actual && actual->size == expected.size &&
         DigestEqual(actual->digest, expected.digest);
}

namespace {
constexpr std::string_view kStatIndexHeader = "crux-stat-index-2\n";
constexpr std::string_view kStatIndexMacDomain = "crux-stat-index-mac-2\n";

Digest StatIndexMac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.Update(kStatIndexMacDomain).Update(body);
  return hasher.GetDigest();
}

std::optional<uint64_t> ParseU64Strict(std::string_view text) {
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

std::optional<int64_t> ParseI64Strict(std::string_view text) {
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

int64_t WallNowNs() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

bool StatIsClean(const FileStatMeta& st, int64_t now_ns) {
  if (st.file_id_lo == 0 && st.file_id_hi == 0) {
    return false;
  }
  const int64_t newest_ns = std::max(st.mtime_ns, st.ctime_ns);
  if (st.mtime_ns <= 0 || newest_ns <= 0 || newest_ns > now_ns) {
    return false;
  }
  return (now_ns - newest_ns) >= kStatIndexRacilyCleanNs;
}

std::optional<std::string_view> StatNextLine(std::string_view& bytes) {
  const auto end = bytes.find('\n');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto line = bytes.substr(0, end);
  bytes.remove_prefix(end + 1);
  return line;
}

std::optional<std::string_view> StatNextWord(std::string_view& line) {
  const auto end = line.find(' ');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto token = line.substr(0, end);
  line.remove_prefix(end + 1);
  return token;
}
}  // namespace

bool StatIndexBypassed() {
  return EnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL") ==
             std::optional<std::string>("1") ||
         EnvironmentValue("AGNI_INTERNAL_NO_STAT_CACHE") ==
             std::optional<std::string>("1");
}

std::optional<std::string> FormatStatIndex(
    const Digest& secret, const std::vector<StatIndexEntry>& entries,
    size_t max_bytes) {
  const size_t limit = std::min(max_bytes, kStatIndexMaxBytes);
  if (entries.size() > kStatIndexEntryLimit) {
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
            ToHex(entry.blake3_digest) + ' ' + ToHex(entry.product_digest) +
            ' ' + std::to_string(entry.path.size()) + ':' + entry.path + '\n';
    if (kStatIndexHeader.size() + 4 + kHexSize + 1 + body.size() > limit) {
      return std::nullopt;
    }
  }
  std::string text = std::string(kStatIndexHeader) + "mac " +
                     ToHex(StatIndexMac(secret, body)) + '\n' + body;
  if (text.size() > limit) {
    return std::nullopt;
  }
  return text;
}

std::optional<std::vector<StatIndexEntry>> ParseStatIndex(
    const Digest& secret, std::string_view bytes, size_t max_bytes) {
  const size_t limit = std::min(max_bytes, kStatIndexMaxBytes);
  if (bytes.size() > limit || !bytes.starts_with(kStatIndexHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kStatIndexHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexSize + 1 ||
      !bytes.starts_with(kMacTag) || bytes[kMacTag.size() + kHexSize] != '\n') {
    return std::nullopt;
  }
  const auto recorded = ParseHex(bytes.substr(kMacTag.size(), kHexSize));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexSize + 1);
  if (!DigestEqual(*recorded, StatIndexMac(secret, bytes))) {
    return std::nullopt;
  }
  const auto count_line = StatNextLine(bytes);
  if (!count_line || !count_line->starts_with("count ")) {
    return std::nullopt;
  }
  const auto count = ParseU64Strict(count_line->substr(6));
  // Minimum entry line is "e 0 0 0 0 0 0 <64hex> <64hex> 1:a\n" = 148 bytes.
  constexpr size_t kMinEntryBytes = 148;
  if (!count || *count > kStatIndexEntryLimit ||
      *count > bytes.size() / kMinEntryBytes) {
    return std::nullopt;
  }
  std::vector<StatIndexEntry> out;
  out.reserve(static_cast<size_t>(*count));
  std::unordered_set<std::string> seen;
  seen.reserve(static_cast<size_t>(*count));
  for (uint64_t i = 0; i < *count; ++i) {
    auto line = StatNextLine(bytes);
    if (!line || !line->starts_with("e ")) {
      return std::nullopt;
    }
    line->remove_prefix(2);
    const auto dev_s = StatNextWord(*line);
    const auto id_lo_s = StatNextWord(*line);
    const auto id_hi_s = StatNextWord(*line);
    const auto size_s = StatNextWord(*line);
    const auto mtime_s = StatNextWord(*line);
    const auto ctime_s = StatNextWord(*line);
    const auto raw_s = StatNextWord(*line);
    const auto prod_s = StatNextWord(*line);
    if (!dev_s || !id_lo_s || !id_hi_s || !size_s || !mtime_s || !ctime_s ||
        !raw_s || !prod_s) {
      return std::nullopt;
    }
    const auto dev = ParseU64Strict(*dev_s);
    const auto id_lo = ParseU64Strict(*id_lo_s);
    const auto id_hi = ParseU64Strict(*id_hi_s);
    const auto size = ParseU64Strict(*size_s);
    const auto mtime = ParseI64Strict(*mtime_s);
    const auto ctime = ParseI64Strict(*ctime_s);
    const auto raw = ParseHex(*raw_s);
    const auto prod = ParseHex(*prod_s);
    const auto colon = line->find(':');
    if (!dev || !id_lo || !id_hi || !size || !mtime || !ctime || !raw ||
        !prod || colon == std::string_view::npos) {
      return std::nullopt;
    }
    const auto path_len = ParseU64Strict(line->substr(0, colon));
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
      bypass_(bypass || StatIndexBypassed()) {
  if (bypass_ || file_.empty()) {
    return;
  }
  if (DaemonLookupStatIndex(file_, secret_, entries_)) {
    return;
  }
  try {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(file_, ec)) || ec) {
      return;
    }
    const auto read = ReadBounded(file_, kStatIndexMaxBytes);
    if (read.status != BoundedRead::kOk) {
      return;
    }
    if (auto parsed = ParseStatIndex(secret_, read.text, kStatIndexMaxBytes)) {
      entries_.reserve(parsed->size());
      for (auto& entry : *parsed) {
        std::string key = entry.path;
        entries_.emplace(std::move(key), std::move(entry));
      }
      DaemonStoreStatIndex(file_, secret_, entries_);
    }
  } catch (const std::exception&) {
    entries_.clear();
  }
}

std::optional<StatIndex::DualResult> StatIndex::Resolve(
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
      const int64_t now_ns = WallNowNs();
      if (StatIsClean(*st_before, now_ns)) {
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
  prod.Update("crux-file-1\n");
  const auto streamed = StreamFile(raw, file, limit, &prod, bytes_streamed);
  if (!streamed || streamed->more) {
    return std::nullopt;
  }
  const Digest raw_digest = raw.GetDigest();
  const Digest prod_digest = prod.GetDigest();
  if (!bypass_ && st_before) {
    if (const auto st_after = QueryFileStat(file);
        st_after && *st_before == *st_after &&
        st_after->size == streamed->size &&
        StatIsClean(*st_after, WallNowNs())) {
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
        } else if (entries_.size() < kStatIndexEntryLimit) {
          entries_.emplace(
              key, StatIndexEntry{key, *st_after, raw_digest, prod_digest});
          dirty_ = true;
        }
      }
    }
  }
  return DualResult{streamed->size, raw_digest, prod_digest};
}

std::optional<FileDigest> StatIndex::ProductDigestOf(const fs::path& file,
                                                     uint64_t limit, bool* hit,
                                                     uint64_t* streamed) {
  const auto got = Resolve(file, limit, hit, streamed);
  if (!got) {
    return std::nullopt;
  }
  return FileDigest{got->product, got->size};
}

std::optional<FileDigest> StatIndex::CachedProductDigest(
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
  if (!st || st->size > limit || !StatIsClean(*st, WallNowNs())) {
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

void StatIndex::SeedIfClean(const fs::path& file,
                            const std::optional<FileStatMeta>& st_before,
                            std::string_view bytes,
                            const Digest& product_digest) {
  if (bypass_ || !st_before || st_before->size != bytes.size()) {
    return;
  }
  const auto st_after = QueryFileStat(file);
  if (!st_after || !(*st_before == *st_after) ||
      st_after->size != bytes.size() || !StatIsClean(*st_after, WallNowNs())) {
    return;
  }
  const std::string key = ProbePathBytes(file.lexically_normal());
  if (key.empty() || key.find('\n') != std::string::npos) {
    return;
  }
  Hasher raw;
  raw.Update(bytes);
  const Digest raw_digest = raw.GetDigest();
  const std::unique_lock<std::shared_mutex> lock(mu_);
  const auto existing = entries_.find(key);
  if (existing != entries_.end()) {
    existing->second.stat = *st_after;
    existing->second.blake3_digest = raw_digest;
    existing->second.product_digest = product_digest;
    dirty_ = true;
  } else if (entries_.size() < kStatIndexEntryLimit) {
    entries_.emplace(
        key, StatIndexEntry{key, *st_after, raw_digest, product_digest});
    dirty_ = true;
  }
}

std::optional<std::string> StatIndex::RawFingerprintOf(const fs::path& file,
                                                       uint64_t limit,
                                                       bool* hit) {
  const auto got = Resolve(file, limit, hit);
  if (!got) {
    return std::nullopt;
  }
  return ToHex(got->raw);
}

void StatIndex::Save() const {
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
    std::optional<std::string> formatted = FormatStatIndex(secret_, snapshot);
    while (!formatted && !snapshot.empty()) {
      snapshot.resize(snapshot.size() * 3 / 4);
      formatted = FormatStatIndex(secret_, snapshot);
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
          DaemonStoreStatIndex(file_, secret_, entries_);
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
