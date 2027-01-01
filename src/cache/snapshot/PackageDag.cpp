#include "cache/snapshot/PackageDag.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/PackagePlan.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

namespace
{

constexpr std::string_view k_PkgDagDomain = "agni-pkg-dag-1\n";

void SortAndUnique(std::vector<std::string>& values)
{
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

void HashStringList(Hasher& hasher, const std::vector<std::string>& values)
{
    hasher.UpdateField(std::to_string(values.size()));
    for (const auto& value : values)
    {
        hasher.UpdateField(value);
    }
}

auto SortedDirectUpstreams(const SourcePlan& plan, const CompilerPackage& pkg) -> std::vector<std::string>
{
    std::vector<std::string> upstreams;
    upstreams.reserve(pkg.m_Dependencies.size());
    for (const auto& [k_Alias, k_TargetId] : pkg.m_Dependencies)
    {
        if (k_TargetId.empty())
        {
            continue;
        }
        if (plan.m_Packages.contains(k_TargetId))
        {
            upstreams.push_back(k_TargetId);
        }
    }
    SortAndUnique(upstreams);
    return upstreams;
}

} // namespace

auto ResolvedPackageDag::FindNode(std::string_view pkgId) const -> const ResolvedPackageNode*
{
    const auto k_It = m_Nodes.find(std::string(pkgId));
    return k_It == m_Nodes.end() ? nullptr : &k_It->second;
}

auto BuildResolvedPackageDag(const SourcePlan& plan) -> ResolvedPackageDag
{
    ResolvedPackageDag dag;
    dag.m_EntryPackage = plan.m_EntryPackage;

    std::vector<std::string> allPackageIds;
    allPackageIds.reserve(plan.m_Packages.size());
    for (const auto& entry : plan.m_Packages)
    {
        allPackageIds.push_back(entry.first);
    }
    std::sort(allPackageIds.begin(), allPackageIds.end());

    std::unordered_map<std::string, std::vector<std::string>> directUpstreamsByPkg;
    directUpstreamsByPkg.reserve(allPackageIds.size());
    for (const auto& pkgId : allPackageIds)
    {
        const auto k_It = plan.m_Packages.find(pkgId);
        if (k_It != plan.m_Packages.end())
        {
            directUpstreamsByPkg.emplace(pkgId, SortedDirectUpstreams(plan, k_It->second));
        }
    }

    std::unordered_map<std::string, uint8_t> visitState;
    visitState.reserve(allPackageIds.size());
    dag.m_TopoOrder.reserve(allPackageIds.size());

    bool hasCycle = false;

    auto visit = [&](auto& self, const std::string& pkgId) -> void
    {
        if (hasCycle)
        {
            return;
        }
        if (const auto k_StateIt = visitState.find(pkgId); k_StateIt != visitState.end())
        {
            if (k_StateIt->second == 1)
            {
                hasCycle = true;
            }
            return;
        }
        const auto k_UpIt = directUpstreamsByPkg.find(pkgId);
        if (k_UpIt == directUpstreamsByPkg.end())
        {
            return;
        }
        visitState[pkgId] = 1;
        for (const auto& depId : k_UpIt->second)
        {
            self(self, depId);
            if (hasCycle)
            {
                return;
            }
        }
        visitState[pkgId] = 2;
        if (pkgId != plan.m_EntryPackage)
        {
            dag.m_TopoOrder.push_back(pkgId);
        }
    };

    for (const auto& pkgId : allPackageIds)
    {
        visit(visit, pkgId);
        if (hasCycle)
        {
            ResolvedPackageDag emptyDag;
            emptyDag.m_EntryPackage = plan.m_EntryPackage;
            return emptyDag;
        }
    }

    dag.m_Nodes.reserve(dag.m_TopoOrder.size());
    std::unordered_set<std::string> processed;
    processed.reserve(dag.m_TopoOrder.size());

    for (const auto& pkgId : dag.m_TopoOrder)
    {
        const auto k_PkgIt = plan.m_Packages.find(pkgId);
        if (k_PkgIt == plan.m_Packages.end())
        {
            continue;
        }
        const CompilerPackage& pkg = k_PkgIt->second;

        ResolvedPackageNode node;
        node.m_PackageId = pkgId;
        node.m_MutablePath = true;

        if (!pkg.m_Root.empty())
        {
            std::error_code rootEc;
            const Fs::path k_CanonRoot = Fs::weakly_canonical(pkg.m_Root, rootEc);
            if (!rootEc && !k_CanonRoot.empty())
            {
                std::error_code dirEc;
                if (Fs::is_directory(k_CanonRoot, dirEc) && !dirEc)
                {
                    node.m_CanonicalRoot = k_CanonRoot;
                    node.m_RootValid = true;
                }
            }
        }

        if (!pkg.m_Entry.empty())
        {
            std::error_code entryEc;
            const Fs::path k_CanonEntry = Fs::weakly_canonical(pkg.m_Entry, entryEc);
            if (!entryEc && !k_CanonEntry.empty())
            {
                node.m_EntryPath = k_CanonEntry;
            }
        }

        if (const auto k_UpIt = directUpstreamsByPkg.find(pkgId); k_UpIt != directUpstreamsByPkg.end())
        {
            for (const auto& depId : k_UpIt->second)
            {
                if (depId != plan.m_EntryPackage)
                {
                    node.m_DirectUpstreams.push_back(depId);
                }
            }
        }

        size_t level = 0;
        std::vector<std::string> transitive;
        for (const auto& depId : node.m_DirectUpstreams)
        {
            if (!processed.contains(depId))
            {
                continue;
            }
            const auto k_DepNodeIt = dag.m_Nodes.find(depId);
            if (k_DepNodeIt == dag.m_Nodes.end())
            {
                continue;
            }
            const ResolvedPackageNode& depNode = k_DepNodeIt->second;
            level = std::max(level, depNode.m_Level + 1);
            transitive.push_back(depId);
            transitive.insert(transitive.end(), depNode.m_TransitiveUpstreams.begin(),
                              depNode.m_TransitiveUpstreams.end());
        }
        SortAndUnique(transitive);
        node.m_Level = level;
        node.m_TransitiveUpstreams = std::move(transitive);

        if (dag.m_Levels.size() <= node.m_Level)
        {
            dag.m_Levels.resize(node.m_Level + 1);
        }
        dag.m_Levels[node.m_Level].push_back(pkgId);

        dag.m_Nodes.emplace(pkgId, std::move(node));
        processed.insert(pkgId);
    }

    for (auto& levelGroup : dag.m_Levels)
    {
        std::sort(levelGroup.begin(), levelGroup.end());
    }

    Hasher hasher;
    hasher.Update(k_PkgDagDomain);
    hasher.UpdateField(dag.m_EntryPackage);
    hasher.UpdateField(plan.m_Identity);
    hasher.UpdateField(std::to_string(dag.m_TopoOrder.size()));
    for (const auto& pkgId : dag.m_TopoOrder)
    {
        const auto k_NodeIt = dag.m_Nodes.find(pkgId);
        const auto k_PkgIt = plan.m_Packages.find(pkgId);
        if (k_NodeIt == dag.m_Nodes.end() || k_PkgIt == plan.m_Packages.end())
        {
            continue;
        }
        const ResolvedPackageNode& node = k_NodeIt->second;
        const CompilerPackage& pkg = k_PkgIt->second;
        hasher.UpdateField(node.m_PackageId);
        hasher.UpdateField(node.m_CanonicalRoot.generic_string());
        HashStringList(hasher, node.m_DirectUpstreams);
        std::vector<std::string> sortedFeatures = pkg.m_Features;
        SortAndUnique(sortedFeatures);
        HashStringList(hasher, sortedFeatures);
        std::vector<std::string> sortedDeclared = pkg.m_DeclaredFeatures;
        SortAndUnique(sortedDeclared);
        HashStringList(hasher, sortedDeclared);
        hasher.UpdateField(node.m_MutablePath ? "1" : "0");
    }
    dag.m_DagDigest = hasher.GetDigest();

    return dag;
}

auto PackageUnitIndex::Build(const Program& program) -> PackageUnitIndex
{
    PackageUnitIndex index;
    const size_t k_UnitCount = program.m_Units.size();
    for (size_t unitIdx = 0; unitIdx < k_UnitCount; ++unitIdx)
    {
        const auto& unitPtr = program.m_Units[unitIdx];
        if (!unitPtr)
        {
            continue;
        }
        const Unit& unit = *unitPtr;
        if (unit.m_ShippedStd)
        {
            index.m_StdUnits.push_back(unitIdx);
            if (unit.m_SnapshotHydrated)
            {
                index.m_HydratedStdUnits.push_back(unitIdx);
            }
            continue;
        }
        if (unit.m_PackageId.empty())
        {
            continue;
        }

        PackageUnitBucket& bucket = index.m_ByPackage[unit.m_PackageId];
        bucket.m_UnitIndices.push_back(unitIdx);
        if (unit.m_SnapshotHydrated)
        {
            bucket.m_HydratedIndices.push_back(unitIdx);
        }

        const auto k_RecordDep = [&](size_t depIdx)
        {
            if (depIdx >= k_UnitCount || !program.m_Units[depIdx])
            {
                return;
            }
            const Unit& depUnit = *program.m_Units[depIdx];
            if (!depUnit.m_ShippedStd && !depUnit.m_PackageId.empty() && depUnit.m_PackageId != unit.m_PackageId)
            {
                bucket.m_ActualUpstreamPackages.push_back(depUnit.m_PackageId);
            }
        };

        for (const auto& [k_Name, k_DepIdx] : unit.m_Imports)
        {
            k_RecordDep(k_DepIdx);
        }
        for (const auto& [k_Name, k_Symbol] : unit.m_ImportedSymbols)
        {
            k_RecordDep(k_Symbol.m_Unit);
        }
    }

    for (auto& [k_PkgId, bucket] : index.m_ByPackage)
    {
        SortAndUnique(bucket.m_ActualUpstreamPackages);
    }

    return index;
}

auto PackageUnitIndex::FindPackage(std::string_view pkgId) const -> const PackageUnitBucket*
{
    const auto k_It = m_ByPackage.find(std::string(pkgId));
    return k_It == m_ByPackage.end() ? nullptr : &k_It->second;
}

auto PackageUnitIndex::HasHydratedUnits(std::string_view pkgId) const -> bool
{
    const PackageUnitBucket* bucket = FindPackage(pkgId);
    return bucket != nullptr && !bucket->m_HydratedIndices.empty();
}

} // namespace Agni
