#include "analysis/Recheck.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ratio>
#include <string>
#include <utility>
#include <vector>

#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/ItemPaths.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeFacts.hpp"
#include "model/Unit.hpp"
#include "sema/incremental/CheckDirtyBodies.hpp"
#include "sema/incremental/StageBodies.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceOrigin.hpp"
#include "source/Span.hpp"

namespace Agni
{
auto RecheckNonRootBodies(Program& program, const std::vector<DirtyUnitInput>& dirtyUnits, bool executable,
                          uint64_t& borrowWork, double* resolveMsOut, double* borrowMsOut, const PassReport* report)
    -> UnitBodyRecheckOutcome
{
    UnitBodyRecheckOutcome out;
    auto edits = StageBodyChanges(program, dirtyUnits);
    if (!edits)
    {
        out.m_FallbackFull = true;
        return out;
    }
    auto& parsed = edits->m_Parsed;
    const auto& parsedPos = edits->m_ParsedPos;

    // Step 2: Scrub any transient post-check result_shapes left over from previous partition().
    std::erase_if(program.m_ResultShapes,
                  [&](const std::unique_ptr<Enumeration>& shape)
                  {
                      if (!shape->m_PostCheckOnly)
                      {
                          return false;
                      }
                      program.m_Enumerations->erase(shape->m_Name);
                      if (program.m_NominalLayouts)
                      {
                          program.m_NominalLayouts->erase(shape->m_Name);
                      }
                      if (program.m_NominalDepths)
                      {
                          program.m_NominalDepths->erase(shape->m_Name);
                      }
                      return true;
                  });

    // Save O(1) rollback snapshot for every dirty unit + Program append-only table sizes.
    struct SavedBorrowState
    {
        std::vector<bool> m_ReplacesParameters;
        std::vector<Span> m_ReplacementSpans;
        std::vector<ReplacementCall> m_ReplacementCalls;
        ReceiverView m_InferredReceiverView;
    };
    struct SavedPlainFn
    {
        size_t m_FnIndex = 0;
        S m_Body;
        Span m_Span{};
        Span m_LazyBody{};
        bool m_SummarySkipped = false;
        std::vector<Span> m_ParamSpans;
        std::vector<int> m_ParamSymbols;
        std::vector<bool> m_ParamRawAddress;
        std::vector<std::pair<int, std::vector<size_t>>> m_PartialMoves;
    };
    struct SavedUnit
    {
        size_t m_UnitIndex = 0;
        std::string m_OldIface;
        std::unique_ptr<Source> m_Storage;
        Source* m_Source = nullptr;
        SourceOrigin m_Origin;
        std::vector<const Module*> m_ImplicitImportUses;
        std::vector<Span> m_InactiveSpans;
        std::vector<Span> m_ImportSpans, m_StructSpans, m_EnumSpans, m_AliasSpans, m_IfaceSpans, m_ConformSpans;
        std::vector<std::vector<Span>> m_StructFieldSpans, m_EnumVariantSpans;
        std::vector<SavedPlainFn> m_Fns;
        std::vector<SavedBorrowState> m_AllFnBorrows;
        std::vector<SavedBorrowState> m_SynthBorrows;
    };
    std::vector<SavedUnit> snapshots;
    snapshots.reserve(parsed.size());
    const size_t k_SavedStructInsts = program.m_StructureInstances.size();
    const size_t k_SavedEnumInsts = program.m_EnumerationInstances.size();
    const size_t k_SavedTuples = program.m_TupleStructures.size();
    const size_t k_SavedResultShapes = program.m_ResultShapes.size();
    const size_t k_SavedClosures = program.m_ClosureEnvironments.size();
    const size_t k_SavedAsyncPolls = program.m_AsyncPolls.size();
    const size_t k_SavedConstFnsSize = program.m_ConstFunctions.size();
    const size_t k_SavedConformancesSize = program.m_Conformances.size();
    const size_t k_SavedAssocTypesSize = program.m_AssociatedTypes.size();
    const size_t k_SavedAssocConstsSize = program.m_AssociatedConsts.size();
    const size_t k_SavedConformanceMethodsSize = program.m_ConformanceMethods.size();
    const size_t k_SavedConformanceHomesSize = program.m_ConformanceHomes.size();
    const size_t k_SavedTypeNameBytesSpent = program.m_TypeNameBytesSpent;
    const size_t k_SavedAliasResultPositions = program.m_AliasResultPositions;
    const uint64_t k_SavedBodyEffects = program.m_BodyEffects;
    const size_t k_SavedInstanceNameBytes = program.m_InstanceNameBytes;
    const bool k_SavedHasConstFor = program.m_HasConstFor;
    const bool k_SavedExecutableBuild = program.m_ExecutableBuild;
    const size_t k_SavedTypeNameBudget = program.m_TypeNameBudget;
    const size_t k_SavedAliasResultBudget = program.m_AliasResultBudget;
    const size_t k_SavedTypeNameBytesPrior = program.m_TypeNameBytesPrior;
    const size_t k_SavedTypeNameBytesStart = program.m_TypeNameBytesStart;
    const bool k_SavedReclaimFailed = program.m_ReclaimFailed;
    const bool k_SavedSnapshotReclaimFailed = program.m_SnapshotReclaimFailed;

    // Step 3: Snapshot and install new plain bodies & updated spans into each dirty unit.
    for (size_t input = 0; input < parsed.size(); ++input)
    {
        auto& p = parsed[input];
        auto& unit = *program.m_Units[p.m_UnitIndex];
        SavedUnit snap;
        snap.m_UnitIndex = p.m_UnitIndex;
        snap.m_OldIface = InterfaceText(unit.m_Module);
        snap.m_Storage = std::move(unit.m_Storage);
        snap.m_Source = unit.m_Source;
        snap.m_Origin = unit.m_Origin;
        snap.m_ImplicitImportUses = unit.m_ImplicitImportUses;
        snap.m_InactiveSpans = std::move(unit.m_InactiveSpans);
        snap.m_ImportSpans.reserve(unit.m_Module.m_Imports.size());
        for (size_t i = 0; i < unit.m_Module.m_Imports.size(); ++i)
        {
            snap.m_ImportSpans.push_back(unit.m_Module.m_Imports[i].m_Span);
            unit.m_Module.m_Imports[i].m_Span = p.m_Module.m_Imports[i].m_Span;
        }
        snap.m_StructSpans.reserve(unit.m_Module.m_Structures.size());
        snap.m_StructFieldSpans.resize(unit.m_Module.m_Structures.size());
        for (size_t i = 0; i < unit.m_Module.m_Structures.size(); ++i)
        {
            snap.m_StructSpans.push_back(unit.m_Module.m_Structures[i].m_Span);
            unit.m_Module.m_Structures[i].m_Span = p.m_Module.m_Structures[i].m_Span;
            const size_t k_Fc =
                std::min(unit.m_Module.m_Structures[i].m_Fields.size(), p.m_Module.m_Structures[i].m_Fields.size());
            snap.m_StructFieldSpans[i].reserve(k_Fc);
            for (size_t f = 0; f < k_Fc; ++f)
            {
                snap.m_StructFieldSpans[i].push_back(unit.m_Module.m_Structures[i].m_Fields[f].m_Span);
                unit.m_Module.m_Structures[i].m_Fields[f].m_Span = p.m_Module.m_Structures[i].m_Fields[f].m_Span;
            }
        }
        snap.m_EnumSpans.reserve(unit.m_Module.m_Enumerations.size());
        snap.m_EnumVariantSpans.resize(unit.m_Module.m_Enumerations.size());
        for (size_t i = 0; i < unit.m_Module.m_Enumerations.size(); ++i)
        {
            snap.m_EnumSpans.push_back(unit.m_Module.m_Enumerations[i].m_Span);
            unit.m_Module.m_Enumerations[i].m_Span = p.m_Module.m_Enumerations[i].m_Span;
            const size_t k_Vc = std::min(unit.m_Module.m_Enumerations[i].m_Variants.size(),
                                         p.m_Module.m_Enumerations[i].m_Variants.size());
            snap.m_EnumVariantSpans[i].reserve(k_Vc);
            for (size_t v = 0; v < k_Vc; ++v)
            {
                snap.m_EnumVariantSpans[i].push_back(unit.m_Module.m_Enumerations[i].m_Variants[v].m_Span);
                unit.m_Module.m_Enumerations[i].m_Variants[v].m_Span =
                    p.m_Module.m_Enumerations[i].m_Variants[v].m_Span;
            }
        }
        snap.m_AliasSpans.reserve(unit.m_Module.m_Aliases.size());
        for (size_t i = 0; i < unit.m_Module.m_Aliases.size(); ++i)
        {
            snap.m_AliasSpans.push_back(unit.m_Module.m_Aliases[i].m_Span);
            unit.m_Module.m_Aliases[i].m_Span = p.m_Module.m_Aliases[i].m_Span;
        }
        snap.m_IfaceSpans.reserve(unit.m_Module.m_Interfaces.size());
        for (size_t i = 0; i < unit.m_Module.m_Interfaces.size(); ++i)
        {
            snap.m_IfaceSpans.push_back(unit.m_Module.m_Interfaces[i].m_Span);
            unit.m_Module.m_Interfaces[i].m_Span = p.m_Module.m_Interfaces[i].m_Span;
        }
        snap.m_ConformSpans.reserve(unit.m_Module.m_Conformances.size());
        for (size_t i = 0; i < unit.m_Module.m_Conformances.size(); ++i)
        {
            snap.m_ConformSpans.push_back(unit.m_Module.m_Conformances[i].m_Span);
            unit.m_Module.m_Conformances[i].m_Span = p.m_Module.m_Conformances[i].m_Span;
        }
        // Snapshot borrow fields for ALL functions and synthesized_methods in this dirty unit,
        // because check_borrows_units visits every function & synthesized method in dirty units.
        snap.m_AllFnBorrows.reserve(unit.m_Module.m_Functions.size());
        for (const auto& f : unit.m_Module.m_Functions)
        {
            snap.m_AllFnBorrows.push_back(SavedBorrowState{f.m_ReplacesParameters, f.m_ReplacementSpans,
                                                           f.m_ReplacementCalls, f.m_InferredReceiverView});
        }
        snap.m_SynthBorrows.reserve(unit.m_Module.m_SynthesizedMethods.size());
        for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
        {
            if (fp)
            {
                snap.m_SynthBorrows.push_back(SavedBorrowState{fp->m_ReplacesParameters, fp->m_ReplacementSpans,
                                                               fp->m_ReplacementCalls, fp->m_InferredReceiverView});
            }
            else
            {
                snap.m_SynthBorrows.emplace_back();
            }
        }
        snap.m_Fns.reserve(p.m_ReplaceableFns.size());
        for (const size_t k_Fi : p.m_ReplaceableFns)
        {
            auto& of = unit.m_Module.m_Functions[k_Fi];
            auto& nf = p.m_Module.m_Functions[k_Fi];
            SavedPlainFn sf;
            sf.m_FnIndex = k_Fi;
            sf.m_Body = std::move(of.m_Body);
            sf.m_Span = of.m_Span;
            sf.m_LazyBody = of.m_LazyBody;
            sf.m_SummarySkipped = of.m_SummarySkipped;
            sf.m_ParamSpans.reserve(of.m_Parameters.size());
            sf.m_ParamSymbols.reserve(of.m_Parameters.size());
            sf.m_ParamRawAddress.reserve(of.m_Parameters.size());
            for (size_t pi = 0; pi < of.m_Parameters.size(); ++pi)
            {
                sf.m_ParamSpans.push_back(of.m_Parameters[pi].m_Span);
                sf.m_ParamSymbols.push_back(of.m_Parameters[pi].m_Symbol);
                sf.m_ParamRawAddress.push_back(of.m_Parameters[pi].m_RawAddress);
                of.m_Parameters[pi].m_Span = nf.m_Parameters[pi].m_Span;
                of.m_Parameters[pi].m_Symbol = -1;
                of.m_Parameters[pi].m_RawAddress = false;
            }
            sf.m_PartialMoves = std::move(of.m_PartialMoves);
            of.m_Body = std::move(nf.m_Body);
            of.m_Span = nf.m_Span;
            of.m_LazyBody = {};
            of.m_SummarySkipped = false;
            of.m_ReplacesParameters.assign(of.m_Parameters.size(), false);
            of.m_ReplacementSpans.assign(of.m_Parameters.size(), Span{});
            of.m_ReplacementCalls.clear();
            of.m_InferredReceiverView = {};
            of.m_PartialMoves.clear();
            snap.m_Fns.push_back(std::move(sf));
        }
        unit.m_Storage = std::move(p.m_Source);
        unit.m_Source = unit.m_Storage.get();
        unit.m_Origin = {std::nullopt, dirtyUnits[input].m_ReadStat};
        unit.m_InactiveSpans = std::move(p.m_Inactive);
        snapshots.push_back(std::move(snap));
    }

    const auto k_Rollback = [&]()
    {
        const bool k_UnrolledRegistryGrew = program.m_ConstFunctions.size() != k_SavedConstFnsSize ||
                                            program.m_Conformances.size() != k_SavedConformancesSize ||
                                            program.m_AssociatedTypes.size() != k_SavedAssocTypesSize ||
                                            program.m_AssociatedConsts.size() != k_SavedAssocConstsSize ||
                                            program.m_ConformanceMethods.size() != k_SavedConformanceMethodsSize ||
                                            program.m_ConformanceHomes.size() != k_SavedConformanceHomesSize;
        const auto k_PopTail = [&](auto& vec, auto& map, size_t keep)
        {
            while (vec.size() > keep)
            {
                const auto& key = vec.back()->m_Type.m_Name.Str();
                map->erase(key);
                if (program.m_NominalLayouts)
                {
                    program.m_NominalLayouts->erase(key);
                }
                if (program.m_NominalDepths)
                {
                    program.m_NominalDepths->erase(key);
                }
                if (program.m_NominalContainsArray)
                {
                    program.m_NominalContainsArray->erase(key);
                }
                vec.pop_back();
            }
        };
        if (program.m_ClosureEnvironments.size() > k_SavedClosures)
        {
            std::vector<const Structure*> droppedOps;
            for (size_t i = k_SavedClosures; i < program.m_ClosureEnvironments.size(); ++i)
            {
                if (program.m_ClosureEnvironments[i] && program.m_ClosureEnvironments[i]->m_AsyncFn)
                {
                    droppedOps.push_back(program.m_ClosureEnvironments[i].get());
                }
            }
            if (!droppedOps.empty())
            {
                for (const auto& u : program.m_Units)
                {
                    for (auto& f : u->m_Module.m_Functions)
                    {
                        if (std::ranges::find(droppedOps, f.m_AsyncOp) != droppedOps.end())
                        {
                            f.m_AsyncOp = nullptr;
                        }
                    }
                    for (const auto& fp : u->m_Module.m_SynthesizedMethods)
                    {
                        if (fp && std::ranges::find(droppedOps, fp->m_AsyncOp) != droppedOps.end())
                        {
                            fp->m_AsyncOp = nullptr;
                        }
                    }
                }
            }
        }
        k_PopTail(program.m_StructureInstances, program.m_Structures, k_SavedStructInsts);
        k_PopTail(program.m_EnumerationInstances, program.m_Enumerations, k_SavedEnumInsts);
        k_PopTail(program.m_TupleStructures, program.m_Structures, k_SavedTuples);
        k_PopTail(program.m_ClosureEnvironments, program.m_Structures, k_SavedClosures);
        while (program.m_ResultShapes.size() > k_SavedResultShapes)
        {
            const auto& key = program.m_ResultShapes.back()->m_Name;
            program.m_Enumerations->erase(key);
            if (program.m_NominalLayouts)
            {
                program.m_NominalLayouts->erase(key);
            }
            if (program.m_NominalDepths)
            {
                program.m_NominalDepths->erase(key);
            }
            if (program.m_NominalContainsArray)
            {
                program.m_NominalContainsArray->erase(key);
            }
            program.m_ResultShapes.pop_back();
        }
        if (program.m_AsyncPolls.size() > k_SavedAsyncPolls)
        {
            std::vector<const Function*> droppedPolls;
            for (size_t i = k_SavedAsyncPolls; i < program.m_AsyncPolls.size(); ++i)
            {
                if (program.m_AsyncPolls[i])
                {
                    droppedPolls.push_back(program.m_AsyncPolls[i].get());
                }
            }
            if (!droppedPolls.empty())
            {
                for (const auto& u : program.m_Units)
                {
                    for (auto& f : u->m_Module.m_Functions)
                    {
                        if (std::ranges::find(droppedPolls, f.m_AsyncPoll) != droppedPolls.end())
                        {
                            f.m_AsyncPoll = nullptr;
                        }
                    }
                    for (const auto& fp : u->m_Module.m_SynthesizedMethods)
                    {
                        if (fp && std::ranges::find(droppedPolls, fp->m_AsyncPoll) != droppedPolls.end())
                        {
                            fp->m_AsyncPoll = nullptr;
                        }
                    }
                }
            }
            program.m_AsyncPolls.resize(k_SavedAsyncPolls);
        }
        program.m_InstanceBoundChecks.clear();
        program.m_AliasBoundChecks.clear();
        program.m_DeferredStorage.clear();
        program.m_DeferredCopy.clear();
        program.m_DeferredBounds.clear();
        program.m_UnsettledInstances.clear();
        program.m_InstanceNesting = 0;
        program.m_TemplateFields = 0;
        program.m_OpaquePointee = false;
        program.m_TypeNesting = 0;
        program.m_AliasLevel = 0;
        program.m_AliasTargetsResolving = 0;
        program.m_TypeParameters = nullptr;
        program.m_CheckingUnit = nullptr;
        program.m_CheckingPhase = Program::k_PhaseOther;
        program.m_TypeNameBytesSpent = k_SavedTypeNameBytesSpent;
        program.m_AliasResultPositions = k_SavedAliasResultPositions;
        program.m_BodyEffects = k_SavedBodyEffects;
        program.m_InstanceNameBytes = k_SavedInstanceNameBytes;
        program.m_HasConstFor = k_SavedHasConstFor;
        program.m_ExecutableBuild = k_SavedExecutableBuild;
        program.m_TypeNameBudget = k_SavedTypeNameBudget;
        program.m_AliasResultBudget = k_SavedAliasResultBudget;
        program.m_TypeNameBytesPrior = k_SavedTypeNameBytesPrior;
        program.m_TypeNameBytesStart = k_SavedTypeNameBytesStart;
        program.m_ReclaimFailed = k_SavedReclaimFailed;
        program.m_SnapshotReclaimFailed = k_SavedSnapshotReclaimFailed;
        program.m_TypeFacts.reset();
        program.m_ResultPositionMemo.reset();
        for (auto& snap : snapshots)
        {
            auto& unit = *program.m_Units[snap.m_UnitIndex];
            unit.m_Storage = std::move(snap.m_Storage);
            unit.m_Source = snap.m_Source;
            unit.m_Origin = snap.m_Origin;
            unit.m_ImplicitImportUses = std::move(snap.m_ImplicitImportUses);
            unit.m_InactiveSpans = std::move(snap.m_InactiveSpans);
            for (size_t i = 0; i < snap.m_ImportSpans.size(); ++i)
            {
                unit.m_Module.m_Imports[i].m_Span = snap.m_ImportSpans[i];
            }
            for (size_t i = 0; i < snap.m_StructSpans.size(); ++i)
            {
                unit.m_Module.m_Structures[i].m_Span = snap.m_StructSpans[i];
                for (size_t f = 0; f < snap.m_StructFieldSpans[i].size(); ++f)
                {
                    unit.m_Module.m_Structures[i].m_Fields[f].m_Span = snap.m_StructFieldSpans[i][f];
                }
            }
            for (size_t i = 0; i < snap.m_EnumSpans.size(); ++i)
            {
                unit.m_Module.m_Enumerations[i].m_Span = snap.m_EnumSpans[i];
                for (size_t v = 0; v < snap.m_EnumVariantSpans[i].size(); ++v)
                {
                    unit.m_Module.m_Enumerations[i].m_Variants[v].m_Span = snap.m_EnumVariantSpans[i][v];
                }
            }
            for (size_t i = 0; i < snap.m_AliasSpans.size(); ++i)
            {
                unit.m_Module.m_Aliases[i].m_Span = snap.m_AliasSpans[i];
            }
            for (size_t i = 0; i < snap.m_IfaceSpans.size(); ++i)
            {
                unit.m_Module.m_Interfaces[i].m_Span = snap.m_IfaceSpans[i];
            }
            for (size_t i = 0; i < snap.m_ConformSpans.size(); ++i)
            {
                unit.m_Module.m_Conformances[i].m_Span = snap.m_ConformSpans[i];
            }
            for (auto& sf : snap.m_Fns)
            {
                auto& f = unit.m_Module.m_Functions[sf.m_FnIndex];
                f.m_Body = std::move(sf.m_Body);
                f.m_Span = sf.m_Span;
                f.m_LazyBody = sf.m_LazyBody;
                f.m_SummarySkipped = sf.m_SummarySkipped;
                for (size_t pi = 0; pi < sf.m_ParamSpans.size(); ++pi)
                {
                    f.m_Parameters[pi].m_Span = sf.m_ParamSpans[pi];
                    f.m_Parameters[pi].m_Symbol = sf.m_ParamSymbols[pi];
                    f.m_Parameters[pi].m_RawAddress = sf.m_ParamRawAddress[pi];
                }
                f.m_PartialMoves = std::move(sf.m_PartialMoves);
            }
            for (size_t i = 0; i < snap.m_AllFnBorrows.size() && i < unit.m_Module.m_Functions.size(); ++i)
            {
                auto& f = unit.m_Module.m_Functions[i];
                auto& sb = snap.m_AllFnBorrows[i];
                f.m_ReplacesParameters = std::move(sb.m_ReplacesParameters);
                f.m_ReplacementSpans = std::move(sb.m_ReplacementSpans);
                f.m_ReplacementCalls = std::move(sb.m_ReplacementCalls);
                f.m_InferredReceiverView = std::move(sb.m_InferredReceiverView);
            }
            for (size_t i = 0; i < snap.m_SynthBorrows.size() && i < unit.m_Module.m_SynthesizedMethods.size(); ++i)
            {
                if (unit.m_Module.m_SynthesizedMethods[i])
                {
                    auto& f = *unit.m_Module.m_SynthesizedMethods[i];
                    auto& sb = snap.m_SynthBorrows[i];
                    f.m_ReplacesParameters = std::move(sb.m_ReplacesParameters);
                    f.m_ReplacementSpans = std::move(sb.m_ReplacementSpans);
                    f.m_ReplacementCalls = std::move(sb.m_ReplacementCalls);
                    f.m_InferredReceiverView = std::move(sb.m_InferredReceiverView);
                }
            }
        }
        if (k_UnrolledRegistryGrew)
        {
            program.m_ReclaimFailed = true;
        }
        program.m_PhasesComplete = true;
        program.m_BorrowsChecked = true;
    };

    std::vector<size_t> orderedDirty;
    orderedDirty.reserve(parsed.size());
    for (const size_t k_U : program.m_Order)
    {
        if (parsedPos.contains(k_U))
        {
            orderedDirty.push_back(k_U);
        }
    }

    auto& root = *program.m_Units[0]->m_Source;
    const size_t k_RootStart = root.m_Diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.m_Units.size());
    for (const auto& unit : program.m_Units)
    {
        starts.emplace_back(unit->m_Source, unit->m_Source->m_Diagnostics.size());
    }

    // The warm driver requests samples. Direct callers may omit either one.
    using Clock = std::chrono::steady_clock;
    const auto k_ResolveT0 = resolveMsOut ? Clock::now() : Clock::time_point{};
    const auto k_Checked = CheckDirtyBodies(program, *edits, orderedDirty, executable, report);
    if (resolveMsOut)
    {
        *resolveMsOut = std::chrono::duration<double, std::milli>(Clock::now() - k_ResolveT0).count();
    }

    // Check if any global registry grew or transient queue is non-empty: if so, roll back cleanly
    // and let the caller fall back to a full check so global tables stay 100% parity-identical.
    const bool k_GlobalGrew =
        program.m_StructureInstances.size() != k_SavedStructInsts ||
        program.m_EnumerationInstances.size() != k_SavedEnumInsts ||
        program.m_TupleStructures.size() != k_SavedTuples || program.m_ResultShapes.size() != k_SavedResultShapes ||
        program.m_ClosureEnvironments.size() != k_SavedClosures || program.m_AsyncPolls.size() != k_SavedAsyncPolls ||
        program.m_ConstFunctions.size() != k_SavedConstFnsSize ||
        program.m_Conformances.size() != k_SavedConformancesSize ||
        program.m_AssociatedTypes.size() != k_SavedAssocTypesSize ||
        program.m_AssociatedConsts.size() != k_SavedAssocConstsSize ||
        program.m_ConformanceMethods.size() != k_SavedConformanceMethodsSize ||
        program.m_ConformanceHomes.size() != k_SavedConformanceHomesSize || !program.m_InstanceBoundChecks.empty() ||
        !program.m_AliasBoundChecks.empty() || !program.m_DeferredCopy.empty() || !program.m_DeferredBounds.empty() ||
        !program.m_DeferredStorage.empty() || !program.m_UnsettledInstances.empty();

    bool anyDirtyDiag = k_Checked == BodyCheckStatus::Stopped;
    bool hitBudget = false;
    for (const size_t k_U : orderedDirty)
    {
        for (const auto& d : program.m_Units[k_U]->m_Source->m_Diagnostics)
        {
            anyDirtyDiag = true;
            if (d.m_Code == "E0002")
            {
                hitBudget = true;
            }
        }
    }
    if (hitBudget || program.m_ReclaimFailed || program.m_SnapshotReclaimFailed || (!anyDirtyDiag && k_GlobalGrew))
    {
        k_Rollback();
        out.m_FallbackFull = true;
        return out;
    }
    if (anyDirtyDiag)
    {
        // Merge dirty-unit type diagnostics into root with exact spelling, then roll back so the
        // cached Program stays 100% clean for the next build (`edit -> error -> fix` stays warm!).
        if (k_GlobalGrew)
        {
            // If a failing body also created a new instance/result_shape before failing, fall back
            // cleanly just in case an instance bound error would differ on full check.
            k_Rollback();
            out.m_FallbackFull = true;
            return out;
        }
        MergeDiagnostics(root, k_RootStart, starts);
        SpellItemPaths(program, root, k_RootStart);
        k_Rollback();
        out.m_SyntaxOrCheckError = true;
        return out;
    }

    // Step 5: Run borrow checking for ONLY `ordered_dirty`!
    const auto k_BorrowT0 = borrowMsOut ? Clock::now() : Clock::time_point{};
    const bool k_BorrowStopped = !TryCheckBorrowsUnits(program, orderedDirty, borrowWork, report);
    if (borrowMsOut)
    {
        *borrowMsOut = std::chrono::duration<double, std::milli>(Clock::now() - k_BorrowT0).count();
    }
    if (k_BorrowStopped || root.m_Diagnostics.size() > k_RootStart)
    {
        bool borrowBudget = false;
        for (size_t i = k_RootStart; i < root.m_Diagnostics.size(); ++i)
        {
            if (root.m_Diagnostics[i].m_Code == "E0002")
            {
                borrowBudget = true;
                break;
            }
        }
        k_Rollback();
        if (borrowBudget)
        {
            root.m_Diagnostics.resize(k_RootStart);
            out.m_FallbackFull = true;
        }
        else
        {
            out.m_SyntaxOrCheckError = true;
            out.m_FailedInBorrow = true;
        }
        return out;
    }

    // Step 6: Post-check interface verification (catches `replaces_parameters` flips on ANY pub /
    // conformance function or synthesized method AND `inline_projection` changes!).
    const auto k_ExternallyCallableFn = [](const Function& f)
    {
        return f.m_PublicSymbol || f.m_ConformanceStatement.has_value() || !f.m_AlsoImplements.empty() ||
               f.m_ConformanceQualifier.HasValue() || f.m_DefaultBodyTemplate;
    };
    const auto k_ReceiverViewChanged = [](const ReceiverView& cur, const ReceiverView& oldRv) -> bool
    {
        if (cur.m_Active != oldRv.m_Active || cur.m_Entries.size() != oldRv.m_Entries.size())
        {
            return true;
        }
        for (size_t ei = 0; ei < oldRv.m_Entries.size(); ++ei)
        {
            const auto& a = cur.m_Entries[ei];
            const auto& b = oldRv.m_Entries[ei];
            if (a.m_Exclusive != b.m_Exclusive || a.m_FieldNames != b.m_FieldNames ||
                a.m_FieldIndices != b.m_FieldIndices)
            {
                return true;
            }
        }
        return false;
    };
    for (const auto& snap : snapshots)
    {
        const auto& unit = *program.m_Units[snap.m_UnitIndex];
        if (InterfaceText(unit.m_Module) != snap.m_OldIface)
        {
            k_Rollback();
            out.m_FallbackFull = true;
            return out;
        }
        for (size_t i = 0; i < unit.m_Module.m_Functions.size() && i < snap.m_AllFnBorrows.size(); ++i)
        {
            const auto& f = unit.m_Module.m_Functions[i];
            const bool k_RvChanged =
                k_ReceiverViewChanged(f.m_InferredReceiverView, snap.m_AllFnBorrows[i].m_InferredReceiverView);
            if (k_ExternallyCallableFn(f) &&
                (f.m_ReplacesParameters != snap.m_AllFnBorrows[i].m_ReplacesParameters || k_RvChanged))
            {
                k_Rollback();
                out.m_FallbackFull = true;
                return out;
            }
        }
        for (size_t i = 0; i < unit.m_Module.m_SynthesizedMethods.size() && i < snap.m_SynthBorrows.size(); ++i)
        {
            const auto& fp = unit.m_Module.m_SynthesizedMethods[i];
            if (fp &&
                (fp->m_ReplacesParameters != snap.m_SynthBorrows[i].m_ReplacesParameters ||
                 k_ReceiverViewChanged(fp->m_InferredReceiverView, snap.m_SynthBorrows[i].m_InferredReceiverView)))
            {
                k_Rollback();
                out.m_FallbackFull = true;
                return out;
            }
        }
    }

    // Step 7: Cap retained_arenas growth per unit so many warm non-root edits cannot hoard
    // slab memory; if pushing would exceed the budget, roll back and ask for a clean rebuild.
    static constexpr size_t k_MaxRetainedArenasPerUnit = 16;
    static constexpr size_t k_MaxRetainedArenaBytes = size_t{8} * 1024 * 1024;
    for (const auto& p : parsed)
    {
        if (!p.m_Module.m_Arena)
        {
            continue;
        }
        const auto& retained = program.m_Units[p.m_UnitIndex]->m_Module.m_RetainedArenas;
        size_t retainedBytes = p.m_Module.m_Arena->AllocatedBytes();
        for (const auto& a : retained)
        {
            if (a)
            {
                retainedBytes += a->AllocatedBytes();
            }
        }
        if (retained.size() >= k_MaxRetainedArenasPerUnit || retainedBytes > k_MaxRetainedArenaBytes)
        {
            k_Rollback();
            out.m_FallbackFull = true;
            return out;
        }
    }

    // Step 8: Commit!
    for (auto& p : parsed)
    {
        if (p.m_Module.m_Arena)
        {
            program.m_Units[p.m_UnitIndex]->m_Module.m_RetainedArenas.push_back(std::move(p.m_Module.m_Arena));
        }
    }
    program.m_PhasesComplete = true;
    program.m_BorrowsChecked = true;
    program.m_TypeFacts.reset();
    program.m_ResultPositionMemo.reset();
    out.m_Applied = true;
    out.m_CheckedUnits = std::move(orderedDirty);
    return out;
}
} // namespace Agni
