#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"

namespace Agni
{

// L4.9: Generalized per-package checked snapshots (`.agnipkgmod`).
struct PackageSourceInput
{
    std::string m_RelPath;
    Digest m_SourceBlake3{};
    FileStatMeta m_Stat{};
    int64_t m_StoredAtNs = 0;
};

// NOLINTNEXTLINE(bugprone-exception-escape): map move allocates on MSVC
struct PackageSnapshot
{
    std::string m_PackageId;
    SplitSurfaceHash m_PackageSurface{};
    std::vector<PackageSnapshotDep> m_UpstreamDeps;
    std::vector<PackageSourceInput> m_StdInputs;
    std::vector<PackageSourceInput> m_FacadeInputs;
    std::vector<std::pair<std::string, PackageSourceInput>> m_UpstreamFacadeInputs;
    std::optional<bool> m_HasReplaceBit;
    StdSnapshot m_Bundle;
};

enum class PackageSnapshotReadStatus : uint8_t
{
    Ok = 0,
    Absent = 1,
    ContextMismatch = 2,
    DeserializationError = 3,
    IoError = 4,
};

// NOLINTNEXTLINE(bugprone-exception-escape): PackageSnapshot move allocates on MSVC
struct PackageSnapshotReadResult
{
    PackageSnapshotReadStatus m_Status = PackageSnapshotReadStatus::Absent;
    std::optional<PackageSnapshot> m_Snapshot;
    size_t m_BytesRead = 0;
    bool m_FromDaemonMem = false;
};

// Share successful checks across packages in a single build. Each package
// must still match its own recorded digest for the shared input.
auto PackageInputsFresh(const PackageSnapshot& snapshot, const std::filesystem::path& root,
                        const std::filesystem::path& packageRoot, int64_t nowNs,
                        std::unordered_map<std::string, Digest>& verified, uint64_t* reusedValidationsOut = nullptr,
                        const std::unordered_map<std::string, std::filesystem::path>* pkgRoots = nullptr) -> bool;

auto PackageSnapshotContextDigest(std::string_view summaryContext, std::string_view packageId,
                                  const std::filesystem::path& packageRoot,
                                  const std::vector<PackageSnapshotDep>& upstreamDeps = {}) -> Digest;

auto SerializePackageSnapshot(const Digest& secret, const Digest& contextDigest, std::string_view packageId,
                              const std::filesystem::path& packageRoot, const SplitSurfaceHash& packageSurface,
                              const std::vector<PackageSnapshotDep>& upstreamDeps, const Program& program,
                              std::optional<bool> hasReplaceBit = std::nullopt,
                              const std::unordered_map<std::string, std::filesystem::path>* pkgRoots = nullptr,
                              std::string* failReasonOut = nullptr) -> std::optional<std::string>;

auto ParsePackageSnapshotDetailed(const Digest& secret, std::string_view expectedPackageId,
                                  const Digest& expectedContextDigest, std::string bytes,
                                  size_t maxBytes = k_StdSnapshotMaxBytes) -> PackageSnapshotReadResult;

auto ReadPackageSnapshotDetailed(const Digest& secret, std::string_view expectedPackageId,
                                 const Digest& expectedContextDigest, const std::filesystem::path& file,
                                 size_t maxBytes = k_StdSnapshotMaxBytes) -> PackageSnapshotReadResult;

auto ParsePackageSnapshot(const Digest& secret, std::string_view expectedPackageId, const Digest& expectedContextDigest,
                          std::string bytes, size_t maxBytes = k_StdSnapshotMaxBytes) -> std::optional<PackageSnapshot>;

auto ReadPackageSnapshot(const Digest& secret, std::string_view expectedPackageId, const Digest& expectedContextDigest,
                         const std::filesystem::path& file, size_t maxBytes = k_StdSnapshotMaxBytes)
    -> std::optional<PackageSnapshot>;

auto WritePackageSnapshot(const std::filesystem::path& dir, std::string_view filename, const std::string& bytes)
    -> bool;

auto HydratePackageSnapshotProgram(
    Program& program, const PackageSnapshot& snapshot,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates = {},
    bool requireSurfaceMatch = false) -> size_t;

auto HydratePackageSnapshotUnits(
    const PackageSnapshot& snapshot, const std::filesystem::path& packageRoot, Program& program,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates = {},
    bool requireSurfaceMatch = false, int64_t nowNs = StdSnapshotNowNs(),
    const std::unordered_map<std::string, std::filesystem::path>* pkgRoots = nullptr) -> bool;

} // namespace Agni
