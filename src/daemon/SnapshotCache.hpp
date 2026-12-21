#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"

namespace Agni
{

// --- 5. In-memory Decoded Snapshot Cache (`std.agnimod` & `.agnipkgmod`) ---

inline constexpr size_t k_SnapshotMemCacheMaxEntries = 64;
inline constexpr size_t k_SnapshotMemCacheMaxBytes = size_t{128} << 20U; // 128 MiB

// Looks up a decoded `StdSnapshot` in the resident daemon by (secret,
// expected_context_digest, verified MAC digest, byte size). Returns nullopt
// outside daemon mode or on miss.
auto DaemonLookupStdSnapshot(const Digest& secret, const Digest& expectedContextDigest, const Digest& contentMac,
                             size_t byteSize) -> std::optional<StdSnapshot>;

// Stores a decoded `StdSnapshot` (with shared raw bytes and pre-decoded program
// tables) in the bounded daemon LRU cache.
void DaemonStoreStdSnapshot(const Digest& secret, const Digest& expectedContextDigest, const Digest& contentMac,
                            size_t byteSize, const StdSnapshot& snapshot);

// NOLINTNEXTLINE(bugprone-exception-escape): PackageSnapshot move allocates on
// MSVC
struct PackageSnapshotLookup
{
    bool m_Hit = false;
    std::optional<PackageSnapshot> m_Snapshot;
    std::optional<FileStatMeta> m_Stat;
    std::optional<std::string> m_FreshBytes;
    std::optional<Digest> m_FreshDigest;
};

// Looks up a decoded `.agnipkgmod` `PackageSnapshot` by canonical path + (secret,
// package_id, context_digest), verified by FileStatMeta (outside 2s racy
// window) or full BLAKE3 digest.
auto DaemonLookupPackageSnapshot(const std::filesystem::path& file, const Digest& secret,
                                 std::string_view expectedPackageId, const Digest& expectedContextDigest,
                                 size_t maxBytes, PackageSnapshotLookup& out) -> bool;

// Stores a decoded `.agnipkgmod` `PackageSnapshot` in the bounded daemon LRU
// cache.
void DaemonStorePackageSnapshot(const std::filesystem::path& file, const Digest& secret,
                                std::string_view expectedPackageId, const Digest& expectedContextDigest,
                                const FileStatMeta& stat, const Digest& contentDigest, const PackageSnapshot& snapshot);

auto DaemonSnapshotMemHitCount() noexcept -> uint64_t;
auto DaemonSnapshotMemMissCount() noexcept -> uint64_t;
void DaemonResetSnapshotMemCounts() noexcept;

} // namespace Agni
