#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cache/snapshot/HydrateInternal.hpp"
#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/StringHash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/PackageDag.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SourceStamp.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using SnapshotInternal::AllReqsLive;
using SnapshotInternal::AstReader;
using SnapshotInternal::BinReader;
using SnapshotInternal::DecodeProgramTables;
using SnapshotInternal::k_MaxVecItems;
using SnapshotInternal::ProgramTablesBlob;
using SnapshotInternal::RawProgramEntry;
using SnapshotInternal::ResolveUnitFn;
using SnapshotInternal::ValidExportRelPath;

auto AttachStdAsyncPoll(Program& program, StdSnapshotUnitFixups::AsyncFnFixup& fixup) -> bool
{
    if (!fixup.m_Fn || !fixup.m_Poll || !fixup.m_Fn->m_AsyncFunction || fixup.m_Fn->m_AsyncPoll)
    {
        return false;
    }
    fixup.m_Poll->m_AsyncBody = fixup.m_Fn;
    fixup.m_Fn->m_AsyncPoll = fixup.m_Poll.get();
    program.m_AsyncPolls.push_back(std::move(fixup.m_Poll));
    return true;
}

namespace
{

auto HydrateSnapshotImpl(Program& program, const StdSnapshot& snapshot, std::string_view pkgIdFilter,
                         bool strictCompleteness, const PackageUnitBucket* targetBucket = nullptr) -> size_t
{
    auto hydration = std::move(program.m_SnapshotHydration);
    program.m_SnapshotHydration.reset();

    const bool k_PkgMode = targetBucket != nullptr || !pkgIdFilter.empty();
    std::optional<PackageUnitIndex> pkgUnitIndex;
    if (k_PkgMode && targetBucket == nullptr)
    {
        pkgUnitIndex = PackageUnitIndex::Build(program);
        targetBucket = pkgUnitIndex->FindPackage(pkgIdFilter);
    }
    const auto k_IsTargetUnit = [&](size_t idx, const Unit& u)
    {
        return k_PkgMode ? (!u.m_ShippedStd && u.m_PackageId == pkgIdFilter) : (u.m_ShippedStd && idx > 0);
    };

    const bool k_SavedHasConstFor = program.m_HasConstFor;
    const size_t k_SavedStdResPos = program.m_StdResultPositions;
    const size_t k_SavedAliasResPos = program.m_AliasResultPositions;
    const size_t k_SavedTypeNameBytes = program.m_TypeNameBytesFull;
    const size_t k_SavedInstNameBytes = program.m_InstanceNameBytes;
    const bool k_SavedHadStructures = (program.m_Structures != nullptr);
    const bool k_SavedHadEnums = (program.m_Enumerations != nullptr);
    const bool k_SavedHadLayouts = (program.m_NominalLayouts != nullptr);
    const bool k_SavedHadDepths = (program.m_NominalDepths != nullptr);
    const bool k_SavedHadBodyChecks = (program.m_NonRootBodyChecks != nullptr);
    const size_t k_SavedAsyncPollsSize = program.m_AsyncPolls.size();
    const size_t k_SavedClosureEnvsSize = program.m_ClosureEnvironments.size();
    const size_t k_SavedStructInstsSize = program.m_StructureInstances.size();
    const size_t k_SavedEnumInstsSize = program.m_EnumerationInstances.size();
    const size_t k_SavedTuplesSize = program.m_TupleStructures.size();
    const size_t k_SavedResultsSize = program.m_ResultShapes.size();
    const size_t k_SavedCforSize = program.m_NonRootBodyChecks ? program.m_NonRootBodyChecks->m_ConstForReqs.size() : 0;
    const size_t k_SavedGedgeSize =
        program.m_NonRootBodyChecks ? program.m_NonRootBodyChecks->m_GenericEdges.size() : 0;
    const size_t k_SavedSassertSize =
        program.m_NonRootBodyChecks ? program.m_NonRootBodyChecks->m_StaticAssertReqs.size() : 0;
    std::vector<std::function<void()>> undoSteps;

    const auto k_AbortAll = [&](const char* why = nullptr) -> size_t
    {
        if (why)
        {
            if (const auto k_Trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP"); k_Trace && *k_Trace == "1")
            {
                std::fprintf(stderr, "[pkg-snap] abort_all: %s\n", why);
            }
        }
        for (auto it = undoSteps.rbegin(); it != undoSteps.rend(); ++it)
        {
            (*it)();
        }
        program.m_AsyncPolls.resize(k_SavedAsyncPollsSize);
        program.m_ClosureEnvironments.resize(k_SavedClosureEnvsSize);
        program.m_StructureInstances.resize(k_SavedStructInstsSize);
        program.m_EnumerationInstances.resize(k_SavedEnumInstsSize);
        program.m_TupleStructures.resize(k_SavedTuplesSize);
        program.m_ResultShapes.resize(k_SavedResultsSize);
        if (!k_SavedHadBodyChecks)
        {
            program.m_NonRootBodyChecks.reset();
        }
        else if (program.m_NonRootBodyChecks)
        {
            program.m_NonRootBodyChecks->m_ConstForReqs.resize(k_SavedCforSize);
            program.m_NonRootBodyChecks->m_GenericEdges.resize(k_SavedGedgeSize);
            program.m_NonRootBodyChecks->m_StaticAssertReqs.resize(k_SavedSassertSize);
        }
        if (!k_SavedHadStructures)
        {
            program.m_Structures.reset();
        }
        if (!k_SavedHadEnums)
        {
            program.m_Enumerations.reset();
        }
        if (!k_SavedHadLayouts)
        {
            program.m_NominalLayouts.reset();
        }
        if (!k_SavedHadDepths)
        {
            program.m_NominalDepths.reset();
        }
        program.m_HasConstFor = k_SavedHasConstFor;
        program.m_StdResultPositions = k_SavedStdResPos;
        program.m_AliasResultPositions = k_SavedAliasResPos;
        program.m_TypeNameBytesFull = k_SavedTypeNameBytes;
        program.m_InstanceNameBytes = k_SavedInstNameBytes;

        if (k_PkgMode)
        {
            if (targetBucket != nullptr)
            {
                for (const size_t k_Idx : targetBucket->m_UnitIndices)
                {
                    program.m_Units[k_Idx]->m_SnapshotHydrated = false;
                }
            }
        }
        else
        {
            for (const auto& u : program.m_Units)
            {
                u->m_SnapshotHydrated = false;
            }
        }
        program.m_HasSnapshotHydrated = std::any_of(program.m_Units.begin(), program.m_Units.end(),
                                                    [](const auto& u)
                                                    {
                                                        return u && u->m_SnapshotHydrated;
                                                    });
        if (k_PkgMode && program.m_HasSnapshotHydrated && hydration)
        {
            program.m_SnapshotHydration = std::move(hydration);
        }
        return 0;
    };

    if (!hydration || hydration->m_AnyStaleOnDisk || hydration->m_UnitFixups.size() != program.m_Units.size())
    {
        return k_AbortAll();
    }
    if (k_PkgMode && (targetBucket == nullptr || targetBucket->m_HydratedIndices.empty()))
    {
        program.m_SnapshotHydration = std::move(hydration);
        return 0;
    }

    // 1. Propagate transitive validity in dependency post-order
    // (`program.order`).
    //    All-or-nothing atomicity: if ANY unit that was decoded from the snapshot
    //    cannot be hydrated (missing fixup or unhydrated dependency), cancel
    //    hydration cleanly.
    for (const size_t k_Idx : program.m_Order)
    {
        const auto& u = *program.m_Units[k_Idx];
        // Package and std snapshots share the loader's fixup table. Leave
        // other packages pending for their own pass in dependency order.
        if (!u.m_SnapshotHydrated || (k_PkgMode && !k_IsTargetUnit(k_Idx, u)) ||
            (!k_PkgMode && k_Idx > 0 && !u.m_ShippedStd && !u.m_PackageId.empty()))
        {
            continue;
        }
        if (!k_IsTargetUnit(k_Idx, u) || !hydration->m_UnitFixups[k_Idx])
        {
            return k_AbortAll();
        }
        for (const auto& [k_Unused, k_DepIdx] : u.m_Imports)
        {
            if (k_DepIdx >= program.m_Units.size())
            {
                return k_AbortAll();
            }
            const auto& dep = *program.m_Units[k_DepIdx];
            if (k_IsTargetUnit(k_DepIdx, dep) ? !dep.m_SnapshotHydrated : !k_PkgMode)
            {
                return k_AbortAll();
            }
        }
        for (const auto& [k_Unused, k_Sym] : u.m_ImportedSymbols)
        {
            if (k_Sym.m_Unit >= program.m_Units.size())
            {
                return k_AbortAll();
            }
            const auto& dep = *program.m_Units[k_Sym.m_Unit];
            if (k_IsTargetUnit(k_Sym.m_Unit, dep) ? !dep.m_SnapshotHydrated : !k_PkgMode)
            {
                return k_AbortAll();
            }
        }
    }

    // Build `live_by_mod` for hydrated target units (plus live upstream units in
    // package mode).
    StringUnorderedMap<size_t> liveByMod;
    size_t hydratedCount = 0;
    if (k_PkgMode)
    {
        for (const size_t k_Idx : targetBucket->m_HydratedIndices)
        {
            const auto& u = *program.m_Units[k_Idx];
            if (u.m_Module.m_Name.empty() || !snapshot.FindModule(u.m_Module.m_Name))
            {
                return k_AbortAll();
            }
            liveByMod.emplace(u.m_Module.m_Name, k_Idx);
            ++hydratedCount;
        }
    }
    else
    {
        for (size_t i = 0; i < program.m_Units.size(); ++i)
        {
            const auto& u = *program.m_Units[i];
            if (u.m_SnapshotHydrated && k_IsTargetUnit(i, u))
            {
                if (u.m_Module.m_Name.empty() || !snapshot.FindModule(u.m_Module.m_Name))
                {
                    return k_AbortAll();
                }
                liveByMod.emplace(u.m_Module.m_Name, i);
                ++hydratedCount;
            }
        }
    }
    if (hydratedCount == 0)
    {
        program.m_SnapshotHydration = std::move(hydration);
        return 0;
    }
    if (k_PkgMode)
    {
        for (size_t i = 0; i < program.m_Units.size(); ++i)
        {
            const auto& u = *program.m_Units[i];
            if (!k_IsTargetUnit(i, u) && !u.m_Module.m_Name.empty())
            {
                liveByMod.try_emplace(u.m_Module.m_Name, i);
            }
        }
    }

    SnapshotInternal::HydrateContext ctx{program, pkgIdFilter, k_PkgMode, liveByMod, undoSteps, {}};
    if (!SnapshotInternal::ApplyUnitFixups(ctx, *hydration))
    {
        return k_AbortAll();
    }

    // 3. Decode & hydrate Program-level tables filtered strictly to
    // `live_by_mod`.
    ProgramTablesBlob ptStorage;
    const ProgramTablesBlob* ptPtr = nullptr;
    if (snapshot.m_RawBytes.empty() && snapshot.m_DecodedProgTables)
    {
        ptPtr = static_cast<const ProgramTablesBlob*>(snapshot.m_DecodedProgTables.get());
    }
    else
    {
        const std::string_view k_Raw = snapshot.RawView();
        if (static_cast<size_t>(snapshot.m_ProgOffset) + snapshot.m_ProgSize > k_Raw.size())
        {
            return k_AbortAll();
        }
        const std::string_view k_ProgBytes(k_Raw.data() + snapshot.m_ProgOffset, snapshot.m_ProgSize);
        if (!DecodeProgramTables(k_ProgBytes, ptStorage))
        {
            return k_AbortAll();
        }
        ptPtr = &ptStorage;
    }
    const ProgramTablesBlob& pt = *ptPtr;

    program.m_HasConstFor = program.m_HasConstFor || pt.m_HasConstFor;
    // Each dependency is hydrated separately. Never publish package costs back
    // into the shared std snapshot when this graph imports more std modules.
    if (pt.m_AliasResultPositions > SIZE_MAX - program.m_AliasResultPositions)
    {
        return k_AbortAll();
    }
    if (!k_PkgMode)
    {
        program.m_StdResultPositions += static_cast<size_t>(pt.m_AliasResultPositions);
    }
    program.m_AliasResultPositions += static_cast<size_t>(pt.m_AliasResultPositions);
    program.m_TypeNameBytesFull += static_cast<size_t>(pt.m_TypeNameBytesSpent);

    if (!SnapshotInternal::HydrateNominalTables(ctx, *hydration, pt) ||
        !SnapshotInternal::HydrateConformanceAndChecks(ctx, pt))
    {
        return k_AbortAll();
    }
    if (strictCompleteness && !SnapshotInternal::CheckHydrationCompleteness(ctx))
    {
        return k_AbortAll(ctx.m_AbortWhy.empty() ? nullptr : ctx.m_AbortWhy.c_str());
    }

    program.m_HasSnapshotHydrated = program.m_HasSnapshotHydrated || (hydratedCount > 0);
    if (hydratedCount > 0 && hydration)
    {
        if (k_PkgMode)
        {
            for (const size_t k_Idx : targetBucket->m_UnitIndices)
            {
                if (k_Idx < hydration->m_UnitFixups.size())
                {
                    hydration->m_UnitFixups[k_Idx].reset();
                }
            }
        }
        else
        {
            for (size_t i = 0; i < program.m_Units.size() && i < hydration->m_UnitFixups.size(); ++i)
            {
                if (program.m_Units[i] && k_IsTargetUnit(i, *program.m_Units[i]))
                {
                    hydration->m_UnitFixups[i].reset();
                }
            }
        }
        const bool k_HasPendingFixups = [&]()
        {
            for (size_t i = 0; i < program.m_Units.size() && i < hydration->m_UnitFixups.size(); ++i)
            {
                if (program.m_Units[i] && program.m_Units[i]->m_SnapshotHydrated && hydration->m_UnitFixups[i])
                {
                    return true;
                }
            }
            return false;
        }();
        if (k_HasPendingFixups)
        {
            program.m_SnapshotHydration = std::move(hydration);
        }
        else if (!hydration->m_ExportRoutes.empty())
        {
            auto keepRoutes = std::make_shared<StdSnapshotHydration>();
            keepRoutes->m_ExportRoutes = std::move(hydration->m_ExportRoutes);
            program.m_SnapshotHydration = std::move(keepRoutes);
        }
    }

    return hydratedCount;
}

} // namespace

auto HydrateStdSnapshotProgram(Program& program, const StdSnapshot& snapshot) -> size_t
{
    return HydrateSnapshotImpl(program, snapshot, {}, false);
}

auto HydrateStandaloneImports(Program& program, const StdSnapshot& snapshot) -> size_t
{
    PackageUnitBucket imports;
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        const auto& unit = *program.m_Units[i];
        if (unit.m_SnapshotHydrated && !unit.m_ShippedStd && unit.m_PackageId.empty())
        {
            imports.m_UnitIndices.push_back(i);
            imports.m_HydratedIndices.push_back(i);
        }
    }
    return HydrateSnapshotImpl(program, snapshot, {}, true, &imports);
}

auto HydratePackageSnapshotProgram(
    Program& program, const PackageSnapshot& snapshot,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates, bool requireSurfaceMatch)
    -> size_t
{
    if (snapshot.m_PackageId.empty())
    {
        return 0;
    }
    if (!upstreamStates.empty() || (requireSurfaceMatch && !snapshot.m_UpstreamDeps.empty()))
    {
        if (!PackageSnapshotDepsMatch(snapshot.m_UpstreamDeps, upstreamStates))
        {
            const PackageUnitIndex k_UnitIndex = PackageUnitIndex::Build(program);
            if (const auto* bucket = k_UnitIndex.FindPackage(snapshot.m_PackageId))
            {
                for (const size_t k_Idx : bucket->m_UnitIndices)
                {
                    program.m_Units[k_Idx]->m_SnapshotHydrated = false;
                }
            }
            return 0;
        }
    }
    return HydrateSnapshotImpl(program, snapshot.m_Bundle, snapshot.m_PackageId, true);
}

auto HydratePackageSnapshotUnits(
    const PackageSnapshot& snapshot, const Fs::path& packageRoot, Program& program,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates, bool requireSurfaceMatch,
    int64_t nowNs, const std::unordered_map<std::string, Fs::path>* pkgRoots) -> bool
{
    std::unordered_map<std::string, Digest> verifiedStd;
    const auto& stdRoot = ShippedStdRoot();
    if (snapshot.m_PackageId.empty() || snapshot.m_Bundle.m_Units.empty())
    {
        return false;
    }
    for (const auto& u : program.m_Units)
    {
        if (u && !u->m_ShippedStd && u->m_PackageId == snapshot.m_PackageId)
        {
            return false;
        }
    }
    if (stdRoot.empty() || !PackageInputsFresh(snapshot, stdRoot, packageRoot, nowNs, verifiedStd, nullptr, pkgRoots))
    {
        return false;
    }
    const size_t k_BaseUnits = program.m_Units.size();
    const size_t k_BaseOrder = program.m_Order.size();
    auto prevHydration = program.m_SnapshotHydration;
    const auto k_Rollback = [&]() -> bool
    {
        program.m_Units.resize(k_BaseUnits);
        program.m_Order.resize(k_BaseOrder);
        program.m_SnapshotHydration = std::move(prevHydration);
        program.m_HasSnapshotHydrated = std::any_of(program.m_Units.begin(), program.m_Units.end(),
                                                    [](const auto& u)
                                                    {
                                                        return u && u->m_SnapshotHydrated;
                                                    });
        return false;
    };

    auto hydration = std::make_shared<StdSnapshotHydration>();
    hydration->m_UnitFixups.resize(k_BaseUnits + snapshot.m_Bundle.m_Units.size());
    if (prevHydration)
    {
        hydration->m_ExportRoutes = prevHydration->m_ExportRoutes;
    }
    std::set<std::tuple<std::string, std::string, std::string, std::string>> seenRoutes;
    for (const auto& route : hydration->m_ExportRoutes)
    {
        seenRoutes.emplace(route.m_FromModule, route.m_SymbolName, route.m_TargetModule, route.m_TargetSymbol);
    }
    for (const auto& route : snapshot.m_Bundle.m_ExportRoutes)
    {
        if (seenRoutes.emplace(route.m_FromModule, route.m_SymbolName, route.m_TargetModule, route.m_TargetSymbol)
                .second)
        {
            hydration->m_ExportRoutes.push_back(route);
        }
    }

    StringUnorderedMap<size_t> byMod;
    for (size_t i = 0; i < k_BaseUnits; ++i)
    {
        if (program.m_Units[i] && !program.m_Units[i]->m_Module.m_Name.empty())
        {
            byMod.try_emplace(program.m_Units[i]->m_Module.m_Name, i);
        }
    }

    for (size_t si = 0; si < snapshot.m_Bundle.m_Units.size(); ++si)
    {
        const auto& uIdx = snapshot.m_Bundle.m_Units[si];
        if (!ValidExportRelPath(uIdx.m_RelPath))
        {
            return k_Rollback();
        }
        const Fs::path k_FullPath = packageRoot.empty() ? Fs::path(uIdx.m_RelPath) : (packageRoot / uIdx.m_RelPath);
        if (!packageRoot.empty())
        {
            FileStatMeta dummy{};
            if (!VerifyStdSnapshotUnitFresh(uIdx, k_FullPath, nowNs, dummy))
            {
                return k_Rollback();
            }
        }
        auto unit = std::make_unique<Unit>();
        unit->m_Storage = std::make_unique<Source>();
        unit->m_Source = unit->m_Storage.get();
        unit->m_PackageId = snapshot.m_PackageId;
        unit->m_RuntimePath = uIdx.m_RuntimePath;
        unit->m_ShippedStd = false;
        unit->m_SnapshotHydrated = true;

        StdSnapshotUnitFixups fixups;
        if (!snapshot.m_Bundle.DecodeUnit(si, k_FullPath, *unit->m_Source, unit->m_Module, unit->m_InactiveSpans,
                                          fixups))
        {
            return k_Rollback();
        }
        const size_t k_NewIdx = program.m_Units.size();
        byMod[unit->m_Module.m_Name] = k_NewIdx;
        hydration->m_UnitFixups[k_NewIdx] = std::move(fixups);
        program.m_Units.push_back(std::move(unit));
    }

    for (size_t si = 0; si < snapshot.m_Bundle.m_Units.size(); ++si)
    {
        const size_t k_Idx = k_BaseUnits + si;
        auto& u = *program.m_Units[k_Idx];
        for (const auto& imp : u.m_Module.m_Imports)
        {
            if (const auto k_It = byMod.find(imp.m_Path); k_It != byMod.end())
            {
                u.m_Imports.emplace(imp.m_Path, k_It->second);
            }
        }
        for (const auto& depMod : snapshot.m_Bundle.m_Units[si].m_DepModules)
        {
            if (const auto k_It = byMod.find(depMod); k_It != byMod.end())
            {
                u.m_Imports.try_emplace(depMod, k_It->second);
            }
        }
    }

    // Topological post-order across decoded package units.
    std::vector<uint8_t> vis(snapshot.m_Bundle.m_Units.size(), 0);
    auto dfs = [&](auto& self, size_t si) -> bool
    {
        if (vis[si] == 2)
        {
            return true;
        }
        if (vis[si] == 1)
        {
            return false;
        }
        vis[si] = 1;
        for (const auto& depMod : snapshot.m_Bundle.m_Units[si].m_DepModules)
        {
            if (const auto k_SOpt = snapshot.m_Bundle.FindModule(depMod))
            {
                if (!self(self, *k_SOpt))
                {
                    return false;
                }
            }
        }
        vis[si] = 2;
        program.m_Order.push_back(k_BaseUnits + si);
        return true;
    };
    for (size_t si = 0; si < snapshot.m_Bundle.m_Units.size(); ++si)
    {
        if (!dfs(dfs, si))
        {
            return k_Rollback();
        }
    }

    program.m_SnapshotHydration = std::move(hydration);
    const size_t k_Hydrated = HydratePackageSnapshotProgram(program, snapshot, upstreamStates, requireSurfaceMatch);
    if (k_Hydrated != snapshot.m_Bundle.m_Units.size())
    {
        return k_Rollback();
    }
    return true;
}

} // namespace Agni
