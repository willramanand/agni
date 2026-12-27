#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/Digest.hpp"

namespace Agni
{

struct Program;
struct SourcePlan;

struct ResolvedPackageNode
{
    std::string m_PackageId;
    std::filesystem::path m_CanonicalRoot;
    std::filesystem::path m_EntryPath;
    std::vector<std::string> m_DirectUpstreams;     // sorted, unique, excludes entry package
    std::vector<std::string> m_TransitiveUpstreams; // sorted, unique
    size_t m_Level = 0;                             // 0 = leaf dependency, max(upstream.level) + 1
    bool m_MutablePath = true; // conservative: path deps remain mutable regardless of version label
    bool m_RootValid = false;
};

// Immutable resolved dependency package DAG built once per request from SourcePlan.
struct ResolvedPackageDag
{
    std::string m_EntryPackage;
    std::vector<std::string> m_TopoOrder;           // deterministic post-order (upstreams before dependents)
    std::vector<std::vector<std::string>> m_Levels; // level-grouped packages (each level sorted ascending by id)
    std::unordered_map<std::string, ResolvedPackageNode> m_Nodes;
    Digest m_DagDigest{};

    [[nodiscard]]
    auto FindNode(std::string_view pkgId) const -> const ResolvedPackageNode*;
};

auto BuildResolvedPackageDag(const SourcePlan& plan) -> ResolvedPackageDag;

struct PackageUnitBucket
{
    std::vector<size_t> m_UnitIndices;
    std::vector<size_t> m_HydratedIndices;
    std::vector<std::string> m_ActualUpstreamPackages; // sorted unique imported non-std package IDs
};

// O(U) single-pass index from package ID -> member units & actual upstream packages
// for one Program generation, replacing repeated O(P * U) full-unit scans.
class PackageUnitIndex
{
public:
    static auto Build(const Program& program) -> PackageUnitIndex;

    [[nodiscard]]
    auto FindPackage(std::string_view pkgId) const -> const PackageUnitBucket*;
    [[nodiscard]]
    auto HasHydratedUnits(std::string_view pkgId) const -> bool;
    [[nodiscard]]
    auto HydratedStdCount() const noexcept -> size_t
    {
        return m_HydratedStdUnits.size();
    }
    [[nodiscard]]
    auto StdUnitIndices() const noexcept -> const std::vector<size_t>&
    {
        return m_StdUnits;
    }
    [[nodiscard]]
    auto HydratedStdUnitIndices() const noexcept -> const std::vector<size_t>&
    {
        return m_HydratedStdUnits;
    }

private:
    std::unordered_map<std::string, PackageUnitBucket> m_ByPackage;
    std::vector<size_t> m_StdUnits;
    std::vector<size_t> m_HydratedStdUnits;
};

} // namespace Agni
