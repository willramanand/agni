#ifndef AGNI_SRC_CACHE_STDLIB_CACHE_H_
#define AGNI_SRC_CACHE_STDLIB_CACHE_H_

// Phase 3A: global shared precompiled stdlib summary & object cache.
//
// Scope: ONLY `shipped_std` units (`unit.shipped_std == true`, never
// user/project units and never
// `<instances>` shards or whole-program CGUs).
//
// Location:
//   - Controlled by `AGNI_STD_CACHE` (fallback `CRUX_STD_CACHE`):
//     - `"off"` / `"0"` / `"false"` -> disabled.
//     - Non-empty path -> use that directory.
//     - Unset/empty -> `%LOCALAPPDATA%/agni/std-cache` on Windows,
//       `$XDG_CACHE_HOME/agni/std-cache` (if absolute) or
//       `$HOME/.cache/agni/std-cache` on POSIX. Never `%TEMP%` / `$TMPDIR`.
//   - Automatically disabled under `--no-incremental` or
//   `--verify-incremental`.
//
// Security & integrity:
//   - Every persisted file is bounded in size, versioned with magic headers,
//   and integrity-checked
//     (keyed MAC under the per-user cache secret + unkeyed BLAKE3 over object
//     bytes) before trust.
//   - All counts are bounded against remaining bytes before any container
//   `.reserve(...)`.
//   - All global cache I/O is best-effort and concurrent-writer safe (atomic
//   temp + rename via
//     `publish_file`): any corruption, truncation, oversize file, symlink, or
//     I/O contention falls back cleanly to local compilation without failing
//     the build.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "cache/products.h"
#include "cache/snapshot/snapshot_store.h"
#include "model/BodySummary.hpp"
#include "partition/Reachability.hpp"

namespace Agni {
struct Program;
constexpr uint64_t kStdCacheDefaultMaxBytes = uint64_t{512}
                                              << 20;  // 512 MiB total cache cap

// Resolves the global stdlib cache directory, or nullopt when disabled or
// unavailable.
std::optional<std::filesystem::path> ResolveStdlibCacheDir(
    bool no_incremental, bool verify_incremental);

// Resolves the total global stdlib cache size budget in bytes
// (`AGNI_STD_CACHE_MAX_MIB`, fallback `CRUX_STD_CACHE_MAX_MIB`; `0` =
// unlimited, default 512 MiB).
uint64_t ResolveStdlibCacheMaxBytes();

class StdlibCache {
 public:
  StdlibCache(std::optional<std::filesystem::path> root, const Digest& secret);

  [[nodiscard]] bool Enabled() const { return enabled_; }
  [[nodiscard]] const std::filesystem::path& Root() const { return root_; }

  // Domain-separated key for storing a stdlib CGU object in the global cache.
  [[nodiscard]] static Digest ObjectKey(const Digest& secret,
                                        const Digest& cgu_key);
  // Domain-separated key for a project-independent stdlib summary context.
  [[nodiscard]] static Digest SummaryContextKey(const Digest& secret,
                                                std::string_view std_context);

  [[nodiscard]] std::filesystem::path ObjectPath(const Digest& cgu_key) const;
  [[nodiscard]] std::filesystem::path ObjectMetaPath(
      const Digest& cgu_key) const;
  [[nodiscard]] std::filesystem::path CalleesPath(const Digest& base_key) const;
  [[nodiscard]] std::filesystem::path SummaryPath(const Digest& ctx_key) const;
  [[nodiscard]] std::filesystem::path ReachPath(const Digest& ctx_key) const;
  [[nodiscard]] std::filesystem::path SnapshotPath(const Digest& ctx_key) const;

  // Verifies integrity (MAC + size + BLAKE3) of the cached stdlib object for
  // `cgu_key` in a single streaming pass and atomically publishes an
  // independent local copy into `local_dest`. Returns the local
  // `product_digest` + size on hit, nullopt on any miss/error.
  [[nodiscard]] std::optional<FileDigest> MaterializeObject(
      const Digest& cgu_key, const std::filesystem::path& local_dest,
      uint64_t* bytes_streamed = nullptr) const;

  // Best-effort atomic publication of a freshly built `shipped_std` object into
  // the global cache.
  void PublishObject(const Digest& cgu_key,
                     const std::filesystem::path& local_object,
                     uint64_t expected_size) const;

  // O2 `cross_unit_inline` callees lookup / publish for a `shipped_std` CGU's
  // `base_key`.
  [[nodiscard]] std::optional<std::vector<std::string>> GetCallees(
      const Digest& base_key) const;
  void PublishCallees(const Digest& base_key,
                      const std::vector<std::string>& callees) const;

  // Project-independent `shipped_std` module summary & reachability bundle load
  // / merge-publish.
  [[nodiscard]] std::optional<SummaryFile> LoadSummaries(
      const Digest& ctx_key) const;
  [[nodiscard]] std::optional<SummaryReachMap> LoadReach(
      const Digest& ctx_key) const;
  void PublishSummaries(const Digest& ctx_key,
                        const SummaryFile& fresh_std_units,
                        const SummaryReachMap& fresh_std_reach) const;

  // Phase 8A: MAC-verified binary checked-stdlib snapshot
  // (`<root>/snapshot/<ctx_key>.cxmod`).
  [[nodiscard]] std::optional<StdSnapshot> LoadSnapshot(
      const Digest& ctx_key, const Digest& expected_context_digest) const;
  void PublishSnapshot(const Digest& ctx_key, const Digest& context_digest,
                       const Program& program,
                       const std::filesystem::path& std_root) const;

  // Evicts oldest-mtime cache entries under `<root>/gc.lock` until total size
  // <= `max_bytes`
  // (`0` = unlimited, no-op).
  void TrimToBudget(uint64_t max_bytes) const;

 private:
  bool CheckDirSafe(const std::filesystem::path& leaf) const;
  void TrimImpl(uint64_t max_bytes, unsigned lock_wait_ms) const;
  void MaybeTrim() const;

  std::filesystem::path root_;
  Digest secret_{};
  bool enabled_ = false;
  mutable std::atomic<uint64_t> written_bytes_{0};
};

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_STDLIB_CACHE_H_
