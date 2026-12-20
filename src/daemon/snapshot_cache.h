#ifndef AGNI_SRC_DAEMON_SNAPSHOT_CACHE_H_
#define AGNI_SRC_DAEMON_SNAPSHOT_CACHE_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "cache/snapshot/package_store.h"
#include "cache/snapshot/snapshot_store.h"

namespace Agni {

// --- 5. In-memory Decoded Snapshot Cache (`std.cxmod` & `.cxpkgmod`) ---

inline constexpr size_t kSnapshotMemCacheMaxEntries = 64;
inline constexpr size_t kSnapshotMemCacheMaxBytes = size_t{128}
                                                    << 20;  // 128 MiB

// Looks up a decoded `StdSnapshot` in the resident daemon by (secret,
// expected_context_digest, verified MAC digest, byte size). Returns nullopt
// outside daemon mode or on miss.
std::optional<StdSnapshot> DaemonLookupStdSnapshot(
    const Digest& secret, const Digest& expected_context_digest,
    const Digest& content_mac, size_t byte_size);

// Stores a decoded `StdSnapshot` (with shared raw bytes and pre-decoded program
// tables) in the bounded daemon LRU cache.
void DaemonStoreStdSnapshot(const Digest& secret,
                            const Digest& expected_context_digest,
                            const Digest& content_mac, size_t byte_size,
                            const StdSnapshot& snapshot);

// NOLINTNEXTLINE(bugprone-exception-escape): PackageSnapshot move allocates on
// MSVC
struct PackageSnapshotLookup {
  bool hit = false;
  std::optional<PackageSnapshot> snapshot;
  std::optional<FileStatMeta> stat;
  std::optional<std::string> fresh_bytes;
  std::optional<Digest> fresh_digest;
};

// Looks up a decoded `.cxpkgmod` `PackageSnapshot` by canonical path + (secret,
// package_id, context_digest), verified by FileStatMeta (outside 2s racy
// window) or full BLAKE3 digest.
bool DaemonLookupPackageSnapshot(const std::filesystem::path& file,
                                 const Digest& secret,
                                 std::string_view expected_package_id,
                                 const Digest& expected_context_digest,
                                 size_t max_bytes, PackageSnapshotLookup& out);

// Stores a decoded `.cxpkgmod` `PackageSnapshot` in the bounded daemon LRU
// cache.
void DaemonStorePackageSnapshot(const std::filesystem::path& file,
                                const Digest& secret,
                                std::string_view expected_package_id,
                                const Digest& expected_context_digest,
                                const FileStatMeta& stat,
                                const Digest& content_digest,
                                const PackageSnapshot& snapshot);

uint64_t DaemonSnapshotMemHitCount() noexcept;
uint64_t DaemonSnapshotMemMissCount() noexcept;
void DaemonResetSnapshotMemCounts() noexcept;

}  // namespace Agni

#endif  // AGNI_SRC_DAEMON_SNAPSHOT_CACHE_H_
