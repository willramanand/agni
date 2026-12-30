#pragma once
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/PackageDag.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StdlibCache.hpp"
#include "model/SurfaceHash.hpp"
namespace Agni
{
struct FilePlan;
struct FileRequest;
struct BuildIdentity;
struct NoopProbe;
struct Timings;
enum class IrFault;

struct SnapshotOptions
{
    bool m_Warm;
    bool m_Retry;
    bool m_SyntaxFailed;
    IrFault m_Fault;
};

auto StdSummaryContext(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity)
    -> std::string;

// Owns the loaded snapshots until the program and its borrowed views are
// destroyed. The active index points into loaded_pkg_snapshots. Clearing the
// index on fallback leaves the original storage alive.
struct SnapshotPlan
{
    SnapshotPlan();
    SnapshotPlan(const SnapshotPlan&) = delete;
    auto operator=(const SnapshotPlan&) -> SnapshotPlan& = delete;
    [[nodiscard]]
    auto Load(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
              NoopProbe& inputProbe, Timings& timings, SnapshotOptions options) -> std::expected<void, std::string>;
    void EnsureStdCache(const FileRequest& fileRequest, const Digest& sec);

    std::optional<StdlibCache> m_StdCache;
    Digest m_StdCtxKey{};
    bool m_StdSnapshotWant = false;
    const std::filesystem::path& m_StdRootCanon;
    Digest m_StdSnapCtxDigest{};
    Digest m_StdSnapKey{};
    std::optional<StdSnapshot> m_StdSnapshot;
    std::optional<ResolvedPackageDag> m_PkgDag;
    std::vector<std::string> m_PkgTopoOrder;
    std::unordered_map<std::string, PackageSnapshot> m_LoadedPkgSnapshots;
    std::unordered_map<std::string, const PackageSnapshot*> m_ActivePkgSnapshots;
    std::unordered_map<std::string, std::filesystem::path> m_PkgRoots;
    std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>> m_PkgUpstreamStates;
};
} // namespace Agni
