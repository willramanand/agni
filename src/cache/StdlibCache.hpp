#pragma once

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
#include "cache/Products.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/BodySummary.hpp"
#include "partition/Reachability.hpp"

namespace Agni
{
struct Program;
constexpr uint64_t k_StdCacheDefaultMaxBytes = uint64_t{512} << 20U; // 512 MiB total cache cap

// Resolves the global stdlib cache directory, or nullopt when disabled or
// unavailable.
auto ResolveStdlibCacheDir(bool noIncremental, bool verifyIncremental) -> std::optional<std::filesystem::path>;

// Resolves the total global stdlib cache size budget in bytes
// (`AGNI_STD_CACHE_MAX_MIB`, fallback `CRUX_STD_CACHE_MAX_MIB`; `0` =
// unlimited, default 512 MiB).
auto ResolveStdlibCacheMaxBytes() -> uint64_t;

class StdlibCache
{
public:
    StdlibCache(std::optional<std::filesystem::path> root, const Digest& secret);

    [[nodiscard]]
    auto Enabled() const -> bool
    {
        return m_Enabled;
    }
    [[nodiscard]]
    auto Root() const -> const std::filesystem::path&
    {
        return m_Root;
    }

    // Domain-separated key for storing a stdlib CGU object in the global cache.
    [[nodiscard]]
    static auto ObjectKey(const Digest& secret, const Digest& cguKey) -> Digest;
    // Domain-separated key for a project-independent stdlib summary context.
    [[nodiscard]]
    static auto SummaryContextKey(const Digest& secret, std::string_view stdContext) -> Digest;

    [[nodiscard]]
    auto ObjectPath(const Digest& cguKey) const -> std::filesystem::path;
    [[nodiscard]]
    auto ObjectMetaPath(const Digest& cguKey) const -> std::filesystem::path;
    [[nodiscard]]
    auto CalleesPath(const Digest& baseKey) const -> std::filesystem::path;
    [[nodiscard]]
    auto SummaryPath(const Digest& ctxKey) const -> std::filesystem::path;
    [[nodiscard]]
    auto ReachPath(const Digest& ctxKey) const -> std::filesystem::path;
    [[nodiscard]]
    auto SnapshotPath(const Digest& ctxKey) const -> std::filesystem::path;

    // Verifies integrity (MAC + size + BLAKE3) of the cached stdlib object for
    // `cgu_key` in a single streaming pass and atomically publishes an
    // independent local copy into `local_dest`. Returns the local
    // `product_digest` + size on hit, nullopt on any miss/error.
    [[nodiscard]]
    auto MaterializeObject(const Digest& cguKey, const std::filesystem::path& localDest,
                           uint64_t* bytesStreamed = nullptr) const -> std::optional<FileDigest>;

    // Best-effort atomic publication of a freshly built `shipped_std` object into
    // the global cache.
    void PublishObject(const Digest& cguKey, const std::filesystem::path& localObject, uint64_t expectedSize) const;

    // O2 `cross_unit_inline` callees lookup / publish for a `shipped_std` CGU's
    // `base_key`.
    [[nodiscard]]
    auto GetCallees(const Digest& baseKey) const -> std::optional<std::vector<std::string>>;
    void PublishCallees(const Digest& baseKey, const std::vector<std::string>& callees) const;

    // Project-independent `shipped_std` module summary & reachability bundle load
    // / merge-publish.
    [[nodiscard]]
    auto LoadSummaries(const Digest& ctxKey) const -> std::optional<SummaryFile>;
    [[nodiscard]]
    auto LoadReach(const Digest& ctxKey) const -> std::optional<SummaryReachMap>;
    void PublishSummaries(const Digest& ctxKey, const SummaryFile& freshStdUnits,
                          const SummaryReachMap& freshStdReach) const;

    // Phase 8A: MAC-verified binary checked-stdlib snapshot
    // (`<root>/snapshot/<ctx_key>.agnimod`).
    [[nodiscard]]
    auto LoadSnapshot(const Digest& ctxKey, const Digest& expectedContextDigest) const -> std::optional<StdSnapshot>;
    void PublishSnapshot(const Digest& ctxKey, const Digest& contextDigest, const Program& program,
                         const std::filesystem::path& stdRoot) const;

    // Evicts oldest-mtime cache entries under `<root>/gc.lock` until total size
    // <= `max_bytes`
    // (`0` = unlimited, no-op).
    void TrimToBudget(uint64_t maxBytes) const;

private:
    auto CheckDirSafe(const std::filesystem::path& leaf) const -> bool;
    void TrimImpl(uint64_t maxBytes, unsigned lockWaitMs) const;
    void MaybeTrim() const;

    std::filesystem::path m_Root;
    Digest m_Secret{};
    bool m_Enabled = false;
    mutable std::atomic<uint64_t> m_WrittenBytes{0};
};

} // namespace Agni
