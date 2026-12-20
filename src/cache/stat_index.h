#ifndef AGNI_SRC_CACHE_STAT_INDEX_H_
#define AGNI_SRC_CACHE_STAT_INDEX_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "cache/manifest.h"
#include "cache/products.h"

namespace Agni {

// Phase 3A: persisted, MAC-verified stat-index (`<cache_root>/stat-index.v1`)
// for fast unchanged-file digest validation. Strictly bypassed under
// `--verify-incremental` or `AGNI_INTERNAL_NO_STAT_CACHE=1`, and guarded by a
// 2-second racily-clean window on both record and lookup.
constexpr size_t kStatIndexEntryLimit = 65536;
constexpr size_t kStatIndexMaxBytes = size_t{8} << 20;        // 8 MiB
constexpr int64_t kStatIndexRacilyCleanNs = 2'000'000'000LL;  // 2 seconds

struct StatIndexEntry {
  std::string path;  // normalized UTF-8 path key
  FileStatMeta stat{};
  Digest blake3_digest{};   // raw unkeyed BLAKE3 of file bytes
  Digest product_digest{};  // keyed BLAKE3 of "crux-file-1\n" + file bytes
  bool operator==(const StatIndexEntry&) const = default;
};

// Returns true when stat caching must be bypassed (`--verify-incremental` or
// `AGNI_INTERNAL_NO_STAT_CACHE=1`).
bool StatIndexBypassed();

// Pure formatting and strict MAC-verified parsing for `stat-index.v1`
// (unit-tested).
std::optional<std::string> FormatStatIndex(
    const Digest& secret, const std::vector<StatIndexEntry>& entries,
    size_t max_bytes = kStatIndexMaxBytes);
std::optional<std::vector<StatIndexEntry>> ParseStatIndex(
    const Digest& secret, std::string_view bytes,
    size_t max_bytes = kStatIndexMaxBytes);

class StatIndex {
 public:
  StatIndex(const Digest& secret, std::filesystem::path file,
            bool bypass = false);
  ~StatIndex() = default;
  StatIndex(const StatIndex&) = delete;
  StatIndex& operator=(const StatIndex&) = delete;

  [[nodiscard]] bool Bypassed() const { return bypass_; }
  // Thread-safe keyed `product_digest` lookup with 2s racily-clean guard and
  // BLAKE3 fallback. Optional per-caller accumulator counts bytes fed to BLAKE3
  // once, even for a dual hash.
  std::optional<FileDigest> ProductDigestOf(const std::filesystem::path& file,
                                            uint64_t limit, bool* hit = nullptr,
                                            uint64_t* streamed = nullptr);
  // Stat-only cache lookup (read-only): returns a cached regular-file digest
  // iff `!bypass_`, current stat matches a recorded clean entry outside the
  // 2-second racily-clean window.
  std::optional<FileDigest> CachedProductDigest(
      const std::filesystem::path& file, uint64_t limit,
      std::optional<FileStatMeta>* observed_stat = nullptr) const;
  // Records an already-verified file digest into the stat index after matching
  // pre/post stats.
  void SeedIfClean(const std::filesystem::path& file,
                   const std::optional<FileStatMeta>& st_before,
                   std::string_view bytes, const Digest& product_digest);
  // Thread-safe raw unkeyed BLAKE3 hex lookup with 2s racily-clean guard and
  // BLAKE3 fallback.
  std::optional<std::string> RawFingerprintOf(const std::filesystem::path& file,
                                              uint64_t limit = kObjectSizeLimit,
                                              bool* hit = nullptr);
  // Atomically persists `<cache_root>/stat-index.v1` when dirty and not
  // bypassed (best effort).
  void Save() const;
  [[nodiscard]] size_t size() const;

 private:
  struct DualResult {
    uint64_t size = 0;
    Digest raw{};
    Digest product{};
  };
  std::optional<DualResult> Resolve(const std::filesystem::path& file,
                                    uint64_t limit, bool* hit,
                                    uint64_t* streamed = nullptr);

  Digest secret_{};
  std::filesystem::path file_;
  bool bypass_ = false;
  mutable std::shared_mutex mu_;
  std::unordered_map<std::string, StatIndexEntry> entries_;
  bool dirty_ = false;
};

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_STAT_INDEX_H_
