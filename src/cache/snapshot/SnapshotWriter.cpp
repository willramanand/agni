#include "cache/snapshot/SnapshotWriter.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/snapshot/SnapshotWriterInternal.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/ModelWriter.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SourceStamp.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

namespace SnapshotInternal
{

auto SerializeSnapshotImpl(const Digest& secret, const Digest& contextDigest, const Program& program,
                           const Fs::path& rootDir, const PtrLookup& ptrs, const std::vector<size_t>& ownedUnitIndices,
                           const StdSnapshot* existingToMerge, bool isPkgMode, std::string* failReasonOut)
    -> std::optional<std::string>
{
    const bool k_TracePkg = [&]
    {
        if (!isPkgMode)
        {
            return false;
        }
        const auto k_Trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
        return k_Trace && *k_Trace == "1";
    }();
    const auto k_FailSnap = [&](const char* why) -> std::optional<std::string>
    {
        if (failReasonOut != nullptr && failReasonOut->empty())
        {
            *failReasonOut = why;
        }
        if (k_TracePkg)
        {
            std::fprintf(stderr, "[pkg-snap] fail_snap: %s\n", why);
        }
        return std::nullopt;
    };
    if (ptrs.m_StdModules.empty() || ownedUnitIndices.empty() || ownedUnitIndices.size() > k_StdSnapshotMaxUnits)
    {
        return k_FailSnap("empty_or_too_many_units");
    }

    const bool k_StrictStdAudit = [&]
    {
        if (isPkgMode)
        {
            return false;
        }
        const auto k_Strict = TryEnvironmentValue("AGNI_INTERNAL_STD_SNAPSHOT_STRICT");
        return k_Strict && *k_Strict == "1";
    }();

    // Refuse if any owned unit had diagnostics, warnings, summary-skipped bodies
    // or embeds â€” a snapshot must be 100% clean, complete, and self-contained.
    std::vector<size_t> validUnitIndices;
    validUnitIndices.reserve(ownedUnitIndices.size());
    for (const size_t k_I : ownedUnitIndices)
    {
        const auto& u = *program.m_Units[k_I];
        if (!u.m_Source || !u.m_Source->m_Diagnostics.empty() || !u.m_Source->m_Warnings.empty() ||
            (!isPkgMode && !u.m_Embedded.empty()) || !u.m_Module.m_Embeds.empty() ||
            !u.m_Module.m_ConditionBlocks.empty())
        {
            return k_FailSnap("unit_not_clean_or_embeds");
        }
        const auto k_RefuseAsync = [&](const Function& f, const char* why)
        {
            if (k_StrictStdAudit)
            {
                std::fprintf(stderr, "internal: std.agnimod refuses %s: %s `%s`\n", u.m_Module.m_Name.c_str(), why,
                             f.m_Name.c_str());
                std::fflush(stderr);
                std::_Exit(70);
            }
            return k_FailSnap("dropped_async_ops");
        };
        for (const auto& f : u.m_Module.m_Functions)
        {
            if (f.m_SummarySkipped || f.m_LazyBody.m_End != 0)
            {
                return k_FailSnap("lazy_or_skipped_fn");
            }
            if (f.m_AsyncBody || (f.m_AsyncFunction != (f.m_AsyncOp && f.m_AsyncPoll)))
            {
                return k_RefuseAsync(f, "async fn with incomplete wiring");
            }
        }
        for (const auto& fp : u.m_Module.m_SynthesizedMethods)
        {
            if (fp && (fp->m_SummarySkipped || fp->m_LazyBody.m_End != 0))
            {
                return k_FailSnap("lazy_synth");
            }
            if (fp && fp->m_AsyncFunction)
            {
                return k_RefuseAsync(*fp, "synthesized async method");
            }
        }
        validUnitIndices.push_back(k_I);
    }

    const auto k_TouchesOwned = [&](const std::set<std::string>& deps) -> bool
    {
        if (!isPkgMode)
        {
            return true;
        }
        for (const auto& d : deps)
        {
            if (ptrs.m_StdModules.contains(d))
            {
                return true;
            }
        }
        return false;
    };

    // 1. Serialize each fresh owned unit into a self-contained blob.
    std::map<std::string, SnapshotUnitRecord> mergedUnits;
    const int64_t k_NowNs = StdSnapshotNowNs();

    for (const size_t k_Idx : validUnitIndices)
    {
        const auto& u = *program.m_Units[k_Idx];
        const std::error_code k_Ec;
        const Fs::path k_Rel = Fs::path(u.m_Source->m_Path).lexically_relative(rootDir);
        const std::string k_RelStr = k_Rel.generic_string();
        if (!SnapshotInternal::ValidExportRelPath(k_RelStr))
        {
            return k_FailSnap("bad_rel_path");
        }
        FileStatMeta st{};
        if (u.m_Origin.m_ReadStat)
        {
            st = *u.m_Origin.m_ReadStat;
        }
        else if (auto q = QueryFileStat(Fs::path(u.m_Source->m_Path)))
        {
            st = *q;
        }
        else
        {
            return k_FailSnap("no_stat");
        }
        if (st.m_Size != u.m_Source->m_Text.size())
        {
            return k_FailSnap("stat_size_mismatch");
        }

        BinWriter bw;
        AstWriter aw{bw, ptrs, true};
        aw.WriteUnitBlob(u, isPkgMode);
        if (!aw.m_Ok || bw.m_Failed)
        {
            const std::string k_Detail =
                !aw.m_FailReason.empty() ? aw.m_FailReason : (bw.m_Failed ? "bin_writer_failed" : "unknown");
            if (failReasonOut != nullptr && failReasonOut->empty())
            {
                *failReasonOut = "unit_blob_write_failed:" + k_Detail;
            }
            if (const auto k_Trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP"); k_Trace && *k_Trace == "1")
            {
                std::fprintf(stderr, "[pkg-snap] drop unit blob: %s (%s)\n", u.m_Module.m_Name.c_str(),
                             k_Detail.c_str());
            }
            return std::nullopt;
        }

        SnapshotUnitRecord rec;
        rec.m_Index.m_ModuleName = u.m_Module.m_Name;
        rec.m_Index.m_RelPath = k_RelStr;
        rec.m_Index.m_RuntimePath = u.m_RuntimePath;
        Hasher sh;
        sh.Update(u.m_Source->m_Text);
        rec.m_Index.m_SourceBlake3 = sh.GetDigest();
        rec.m_Index.m_Stat = st;
        rec.m_Index.m_StoredAtNs = k_NowNs;
        std::set<std::string> deps;
        for (const auto& [k_Unused, k_DepIdx] : u.m_Imports)
        {
            if (k_DepIdx < program.m_Units.size() &&
                ptrs.m_StdModules.contains(program.m_Units[k_DepIdx]->m_Module.m_Name))
            {
                deps.insert(program.m_Units[k_DepIdx]->m_Module.m_Name);
            }
        }
        for (const auto& [k_Unused, k_Sym] : u.m_ImportedSymbols)
        {
            if (k_Sym.m_Unit < program.m_Units.size() &&
                ptrs.m_StdModules.contains(program.m_Units[k_Sym.m_Unit]->m_Module.m_Name))
            {
                deps.insert(program.m_Units[k_Sym.m_Unit]->m_Module.m_Name);
            }
        }
        rec.m_Index.m_DepModules = ToSortedVec(deps);
        rec.m_SourceBytes = u.m_Source->m_Text;
        rec.m_BlobBytes = bw.FinishWithStrings();
        mergedUnits.emplace(rec.m_Index.m_ModuleName, std::move(rec));
    }

    // 2. Classify pure-`shipped_std` instances / tuples / closure envs / result
    // shapes (fixpoint).
    PureStdSelection selection = ClassifyPureStdInstances(program, ptrs, isPkgMode);
    const auto& pureNominals = selection.m_PureNominals;
    const auto& instanceDeps = selection.m_InstanceDeps;

    // 3. Serialize Program-level tables into `ProgramTablesBlob`.
    ProgramTablesBlob pt;
    pt.m_HasConstFor = program.m_HasConstFor;
    // Persist strictly `shipped_std` budget spend so union-merged snapshots never
    // accumulate user/root `alias_result_positions` or `type_name_bytes_spent`
    // across projects.
    pt.m_AliasResultPositions = isPkgMode ? 0 : program.m_StdResultPositions;
    uint64_t stdTypeNameBytes = 0;
    std::unordered_set<std::string> ownedNominals;
    for (const size_t k_Idx : validUnitIndices)
    {
        const auto& u = *program.m_Units[k_Idx];
        if (isPkgMode)
        {
            if (u.m_PackageResultPositions > SIZE_MAX - pt.m_AliasResultPositions)
            {
                return k_FailSnap("result_budget_overflow");
            }
            pt.m_AliasResultPositions += u.m_PackageResultPositions;
        }
        for (const auto& st : u.m_Module.m_Structures)
        {
            stdTypeNameBytes += st.m_Type.m_Name.Str().size();
            ownedNominals.insert(st.m_Type.m_Name.Str());
        }
        for (const auto& en : u.m_Module.m_Enumerations)
        {
            stdTypeNameBytes += en.m_Type.m_Name.Str().size();
            ownedNominals.insert(en.m_Type.m_Name.Str());
        }
    }
    for (const Structure* s : selection.m_KeepStructInsts)
    {
        stdTypeNameBytes += s->m_Type.m_Name.Str().size();
    }
    for (const Enumeration* e : selection.m_KeepEnumInsts)
    {
        stdTypeNameBytes += e->m_Type.m_Name.Str().size();
    }
    for (const Structure* s : selection.m_KeepTuples)
    {
        stdTypeNameBytes += s->m_Type.m_Name.Str().size();
    }
    for (const Structure* s : selection.m_KeepClosures)
    {
        stdTypeNameBytes += s->m_Type.m_Name.Str().size();
    }
    for (const Enumeration* rs : selection.m_KeepResults)
    {
        stdTypeNameBytes += rs->m_Name.size();
    }
    pt.m_TypeNameBytesSpent = stdTypeNameBytes;

    // Closure envs before struct instances: an env instance whose template entry
    // was not written is dropped (its by-name ref would fail every hydrate ->
    // abort_all).
    std::unordered_set<const Structure*> writtenEnvs;
    for (const Structure* s : selection.m_KeepClosures)
    {
        std::set<std::string> deps = instanceDeps.at(s->m_Type.m_Name.Str());
        if (!k_TouchesOwned(deps))
        {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.WriteStructure(*s, true);
        if (!aw.m_Ok || bw.m_Failed)
        {
            continue;
        }
        writtenEnvs.insert(s);
        ownedNominals.insert(s->m_Type.m_Name.Str());
        pt.m_ClosureEnvironments.push_back({s->m_Type.m_Name.Str(), ToSortedVec(deps), bw.FinishWithStrings()});
    }
    // G5.0: a std async fn's unit blob names its operation type by name; without
    // that entry every hydrate of the unit aborts (a permanent warm miss). Refuse
    // to publish instead; under the STRICT audit fail loudly with the dropped
    // operation types.
    std::unordered_set<std::string> stdAsyncOps;
    // keep_closures (a vector) drives the walk, not the pointer-keyed
    // written_envs: iteration order never depends on allocation addresses.
    for (const Structure* s : selection.m_KeepClosures)
    {
        if (s->m_AsyncFn && writtenEnvs.contains(s))
        {
            stdAsyncOps.insert(s->m_Type.m_Name.Str());
        }
    }
    {
        std::vector<std::string> droppedOps;
        // (Synthesized methods are never async: the unit refusal above rejects one
        // that is.)
        for (const size_t k_Idx : validUnitIndices)
        {
            for (const auto& f : program.m_Units[k_Idx]->m_Module.m_Functions)
            {
                if (f.m_AsyncFunction && !writtenEnvs.contains(f.m_AsyncOp))
                {
                    droppedOps.push_back(f.m_AsyncOp->m_Type.m_Name.Str());
                }
            }
        }
        if (!droppedOps.empty())
        {
            if (k_StrictStdAudit)
            {
                std::string names;
                for (const auto& n : droppedOps)
                {
                    names += (names.empty() ? "" : ", ") + n;
                }
                std::fprintf(stderr,
                             "internal: std.agnimod drops %zu std async operation "
                             "type(s) it cannot "
                             "write: %s\n",
                             droppedOps.size(), names.c_str());
                std::fflush(stderr);
                std::_Exit(70);
            }
            return k_FailSnap("dropped_async_ops");
        }
    }
    // A package may have reused a concrete instance from a warm std or upstream
    // snapshot. The consuming build can start with a cold or narrower snapshot.
    // Keep the same concrete instances as a fresh check so reachability sees
    // their destructors. The loader coalesces by name after upstream hydration.
    // Parametric instances still belong to the modules defining their parameters.
    for (const Structure* s : selection.m_KeepStructInsts)
    {
        if (ptrs.m_ClosureEnvToMod.contains(s->m_InstanceOf) && !writtenEnvs.contains(s->m_InstanceOf))
        {
            selection.m_Unwritable.push_back(s->m_Type.m_Name.Str());
            continue;
        }
        std::set<std::string> deps = instanceDeps.at(s->m_Type.m_Name.Str());
        const bool k_Parametric = s->m_Type.m_Traits && s->m_Type.m_Traits->m_Parametric;
        if (isPkgMode && k_Parametric && (s->m_SnapshotHydrated || !k_TouchesOwned(deps)))
        {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.WriteStructure(*s, true);
        if (!aw.m_Ok || bw.m_Failed)
        {
            selection.m_Unwritable.push_back(s->m_Type.m_Name.Str());
            continue;
        }
        ownedNominals.insert(s->m_Type.m_Name.Str());
        pt.m_StructInstances.push_back({s->m_Type.m_Name.Str(), ToSortedVec(deps), bw.FinishWithStrings()});
    }
    for (const Enumeration* e : selection.m_KeepEnumInsts)
    {
        std::set<std::string> deps = instanceDeps.at(e->m_Type.m_Name.Str());
        const bool k_Parametric = e->m_Type.m_Traits && e->m_Type.m_Traits->m_Parametric;
        if (isPkgMode && k_Parametric && (e->m_SnapshotHydrated || !k_TouchesOwned(deps)))
        {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.WriteEnumeration(*e, true);
        if (!aw.m_Ok || bw.m_Failed)
        {
            selection.m_Unwritable.push_back(e->m_Type.m_Name.Str());
            continue;
        }
        ownedNominals.insert(e->m_Type.m_Name.Str());
        pt.m_EnumInstances.push_back({e->m_Type.m_Name.Str(), ToSortedVec(deps), bw.FinishWithStrings()});
    }
    for (const Structure* s : selection.m_KeepTuples)
    {
        std::set<std::string> deps = instanceDeps.at(s->m_Type.m_Name.Str());
        // A reused tuple's fallback unit can be std even if the tuple occurs in
        // this package's API. Fresh tuples retain their real creator below:
        // pulling in tuples from a fresh std check would preempt its trait pass.
        const bool k_Parametric = s->m_Type.m_Traits && s->m_Type.m_Traits->m_Parametric;
        bool pkgKeepTuple = (s->m_SnapshotHydrated && !k_Parametric) || k_TouchesOwned(deps) || deps.empty();
        if (!pkgKeepTuple && s->m_GenericUnit)
        {
            if (const auto k_Uit = ptrs.m_UnitToMod.find(s->m_GenericUnit); k_Uit != ptrs.m_UnitToMod.end())
            {
                pkgKeepTuple = ptrs.m_StdModules.contains(k_Uit->second);
            }
        }
        if (isPkgMode && (!pkgKeepTuple || (s->m_SnapshotHydrated && k_Parametric)))
        {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.WriteStructure(*s, true);
        if (!aw.m_Ok || bw.m_Failed)
        {
            continue;
        }
        ownedNominals.insert(s->m_Type.m_Name.Str());
        pt.m_TupleStructures.push_back({s->m_Type.m_Name.Str(), ToSortedVec(deps), bw.FinishWithStrings()});
    }
    // Debug assert (lanes / tests): a std-pure instance the snapshot cannot carry
    // is a warm-build miss waiting to happen; fail loudly instead of publishing
    // without it.
    if (!selection.m_Unwritable.empty() && k_StrictStdAudit)
    {
        std::string names;
        for (const auto& n : selection.m_Unwritable)
        {
            names += (names.empty() ? "" : ", ") + n;
        }
        std::fprintf(stderr, "internal: std.agnimod drops %zu std instance(s) it cannot write: %s\n",
                     selection.m_Unwritable.size(), names.c_str());
        std::fflush(stderr);
        std::_Exit(70);
    }
    for (const Enumeration* rs : selection.m_KeepResults)
    {
        std::set<std::string> deps = instanceDeps.at(rs->m_Name);
        const bool k_Parametric = rs->m_Type.m_Traits && rs->m_Type.m_Traits->m_Parametric;
        if (isPkgMode && k_Parametric && (rs->m_SnapshotHydrated || !k_TouchesOwned(deps)))
        {
            continue;
        }
        const std::string k_NormMod =
            ptrs.m_StdModules.contains(rs->m_ModuleName)
                ? rs->m_ModuleName
                : (deps.empty() ? (isPkgMode ? *ptrs.m_StdModules.begin() : std::string("std")) : *deps.begin());
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.WriteEnumeration(*rs, true, &k_NormMod);
        if (!aw.m_Ok || bw.m_Failed)
        {
            continue;
        }
        ownedNominals.insert(rs->m_Name);
        pt.m_ResultShapes.push_back({rs->m_Name, ToSortedVec(deps), bw.FinishWithStrings()});
    }

    if (program.m_NominalLayouts)
    {
        for (const auto& [k_K, k_Lay] : *program.m_NominalLayouts)
        {
            if (isPkgMode ? ownedNominals.contains(k_K) : pureNominals.contains(k_K))
            {
                pt.m_NominalLayouts.emplace(k_K, k_Lay);
            }
        }
    }
    if (program.m_NominalDepths)
    {
        for (const auto& [k_K, k_D] : *program.m_NominalDepths)
        {
            if (isPkgMode ? ownedNominals.contains(k_K) : pureNominals.contains(k_K))
            {
                pt.m_NominalDepths.emplace(k_K, k_D);
            }
        }
    }

    if (!WriteProgramConformanceTables(program, ptrs, validUnitIndices, selection, ownedNominals, writtenEnvs,
                                       stdAsyncOps, isPkgMode, k_StrictStdAudit, pt))
    {
        return std::nullopt;
    }

    // 4. Optional union-merge of untouched valid units & Program tables from
    // `existing_to_merge`.
    MergeExistingSnapshot(contextDigest, rootDir, existingToMerge, k_NowNs, mergedUnits, pt);

    // 5. Assemble final binary file.
    return AssembleSnapshotBytes(secret, contextDigest, program, existingToMerge, mergedUnits, pt, k_TracePkg);
}

} // namespace SnapshotInternal

using SnapshotInternal::PtrLookup;
using SnapshotInternal::SerializeSnapshotImpl;

auto SerializeStdSnapshot(const Digest& secret, const Digest& contextDigest, const Program& program,
                          const Fs::path& stdRoot, const StdSnapshot* existingToMerge) -> std::optional<std::string>
{
    if (!program.m_PhasesComplete || !program.m_BorrowsChecked || program.m_Units.empty() ||
        program.m_Units[0]->m_ShippedStd || stdRoot.empty())
    {
        return std::nullopt;
    }
    const PtrLookup k_Ptrs = PtrLookup::Build(program);
    std::vector<size_t> stdUnitIndices;
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        if (program.m_Units[i]->m_ShippedStd)
        {
            stdUnitIndices.push_back(i);
        }
    }
    return SerializeSnapshotImpl(secret, contextDigest, program, stdRoot, k_Ptrs, stdUnitIndices, existingToMerge,
                                 false);
}

} // namespace Agni
