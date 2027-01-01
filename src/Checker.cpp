#include "sema/CheckerInternal.hpp"
#include "sema/conformance/InterfaceGraph.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Agni
{
// Non-replayable body effect (e.g. Closure) that still taints plain functions conservatively.
void RecordBodyEffect(Program& program, SummaryEffect effect)
{
    if (auto* ctx = g_ActiveBodyCtx)
    {
        if (ctx->m_ReplayingEffects)
        {
            return;
        }
        ++ctx->m_NonReplayableEffects;
        if (ctx->m_TraceEffects)
        {
            ctx->m_ActiveEffects.Add(effect);
        }
        return;
    }
    if (const auto* summaries = program.m_BodySummaries; summaries && summaries->m_ReplayingEffects)
    {
        return;
    }
    ++program.m_BodyEffects;
    if (auto* summaries = program.m_BodySummaries; summaries && summaries->m_Trace)
    {
        summaries->m_ActiveEffects.Add(effect);
    }
}
// P2 b4: grows whenever a body check adds program-wide state (every registry a body may add to).
// Memos are left out: they hold the same answer whoever fills them.
auto RegistryEffectMark(const Program& program) -> uint64_t
{
    uint64_t mark = 0;
    mark += program.m_Structures ? program.m_Structures->size() : 0;
    mark += program.m_Enumerations ? program.m_Enumerations->size() : 0;
    mark += program.m_Conformances.size() + program.m_AssociatedTypes.size() + program.m_AssociatedConsts.size() +
            program.m_ConformanceMethods.size() + program.m_ConformanceHomes.size() +
            program.m_ConformanceConditions.size() + program.m_SealedMethods.size() +
            program.m_InstanceBoundChecks.size() + program.m_AliasBoundChecks.size() + program.m_DeferredCopy.size() +
            program.m_DeferredBounds.size() + program.m_DeferredStorage.size() + program.m_UnsettledInstances.size() +
            program.m_ResultShapes.size() + program.m_ClosureEnvironments.size() + program.m_AsyncPolls.size() +
            program.m_StructureInstances.size() + program.m_EnumerationInstances.size() +
            program.m_TupleStructures.size() + program.m_ConstFunctions.size();
    return mark;
}

EffectCaptureScope::EffectCaptureScope(const Program& program) : m_Program(program)
{
    if (auto* active = g_ActiveBodyCtx)
    {
        if (!active->m_RecordingPlain || active->m_ReplayingEffects)
        {
            return;
        }
        m_Ctx = active;
        m_Entered = true;
        ++m_Ctx->m_EffectScopeDepth;
        return;
    }
    auto* s = program.m_BodySummaries;
    if (!s || !s->m_RecordingPlain || s->m_ReplayingEffects)
    {
        return;
    }
    m_Summaries = s;
    m_Entered = true;
    if (s->m_EffectScopeDepth == 0)
    {
        s->m_ScopeEntryReg = RegistryEffectMark(program);
    }
    ++s->m_EffectScopeDepth;
}
// Nested operations contribute to the outer registry delta. Recording
// them again would replay the same effect twice.
auto EffectCaptureScope::Recorder() const -> std::optional<EffectRecorder>
{
    if (m_Ctx && !m_Ctx->m_CaptureFailed && m_Ctx->m_EffectScopeDepth == 1)
    {
        return EffectRecorder(m_Program, m_Ctx->m_CurrentPlainFn, m_Ctx->m_CaptureFailed,
                              m_Ctx->m_Result ? &m_Ctx->m_Result->m_Effects : nullptr,
                              m_Ctx->m_TraceEffects ? &m_Ctx->m_ActiveEffects : nullptr);
    }
    if (m_Summaries && !m_Summaries->m_CaptureFailed && m_Summaries->m_EffectScopeDepth == 1)
    {
        return EffectRecorder(m_Program, m_Summaries->m_CurrentPlainFn, m_Summaries->m_CaptureFailed,
                              &m_Summaries->m_PendingEffects,
                              m_Summaries->m_Trace ? &m_Summaries->m_ActiveEffects : nullptr);
    }
    return std::nullopt;
}
EffectCaptureScope::~EffectCaptureScope()
{
    if (!m_Entered)
    {
        return;
    }
    if (m_Ctx)
    {
        --m_Ctx->m_EffectScopeDepth;
        return;
    }
    --m_Summaries->m_EffectScopeDepth;
    if (m_Summaries->m_EffectScopeDepth == 0)
    {
        m_Summaries->m_ScopeRegDelta += RegistryEffectMark(m_Program) - m_Summaries->m_ScopeEntryReg;
    }
}
Checker::Checker(Program& program, Unit& unit, SemanticOptions options, const PassReport* report)
    : Checker(program, unit, options, *unit.m_Source, nullptr)
{
    if (auto* work = report ? report->m_Work.ForUnit(unit.m_ShippedStd) : nullptr)
    {
        m_BodiesChecked = &work->m_BodiesChecked;
    }
}
Checker::Checker(Program& program, Unit& unit, SemanticOptions options, Source& sourceOverride, uint64_t* bodiesChecked)
    : k_Options(options), m_BodiesChecked(bodiesChecked), m_S(sourceOverride), m_Module(unit.m_Module), m_Unit(unit),
      m_Program(program)
{
    m_VerifyHints = k_Options.m_VerifyHints;
}
void Checker::InitWorkerFrom(Checker& parent)
{
    m_Functions = parent.m_Functions;
    m_Scopes.ModuleScope() = parent.m_Scopes.ModuleScope();
    m_CachedReexportHomes = parent.ReexportHomes();
    m_CachedReexportHomesReady = true;
    m_UserAnnotationsChecked = parent.m_UserAnnotationsChecked;
    m_VerifyHints = parent.m_VerifyHints;
    m_Symbols.InitializeWorkerFrom(parent.m_Symbols);
}
auto Checker::FocusedCursor() const noexcept -> bool
{
    const auto* index = m_Program.m_Resolutions;
    return index && index->m_Probing && index->m_ProbeFocus && !m_Program.m_Units.empty() &&
           &m_Unit == m_Program.m_Units[0].get();
}
auto Checker::CanonicalCurrentFn(const Function* f) const noexcept -> const Function*
{
    return (g_ActiveBodyCtx && g_ActiveBodyCtx->m_CanonicalFn) ? g_ActiveBodyCtx->m_CanonicalFn : f;
}
// Runs before signatures resolve (units deps first) so array lengths can name constants
// declared anywhere in a module or in its imports. Forward const-to-const references stay
// unsupported. Loop 1 (register_functions) runs first, apart, so the types dump can show its
// diagnostics (P3.4b s8 L4).
void Checker::RegisterFunctions()
{
    for (auto& f : m_Module.m_Functions)
    {
        // A parser placeholder (D227) registers poisoned: calls to it abort silently.
        if (!f.m_DestructorTarget.empty() || (f.m_Poisoned && !f.m_Placeholder))
        {
            continue;
        }
        if (!RecoverNonthrowing(m_S,
                                [&]
                                {
                                    // A real function takes a placeholder's name over (D227).
                                    // IS1 A6: a qualified member keys by name + qualifier.
                                    const auto k_Key = f.m_ConformanceQualifier ? QualifiedMemberName(f) : f.m_Name;
                                    if (const auto k_Found = m_Functions.find(k_Key);
                                        k_Found != m_Functions.end() && !k_Found->second->m_Placeholder)
                                    {
                                        FailNonthrowing(m_S, "E0101", "duplicate function '" + k_Key + "'", f.m_Span);
                                        return;
                                    }
                                    // D670: `static_assert` names the assertion in both forms (spec section 13).
                                    if (f.m_Name == "static_assert")
                                    {
                                        FailNonthrowing(m_S, "E0101",
                                                        "'static_assert' is reserved for static assertions", f.m_Span);
                                        return;
                                    }
                                    m_Functions[k_Key] = &f;
                                }))
        {
            f.m_Poisoned = true;
        }
        if (Aborted())
        {
            break;
        }
    }
}
auto Checker::ConstForReqs() const -> const std::vector<Checker::ConstForReq>&
{
    return m_FnConstForReqs;
}
auto Checker::StaticAssertReqs() const -> const std::vector<Checker::StaticAssertReq>&
{
    return m_FnStaticAssertReqs;
}
auto Checker::ConcreteCalls() const -> const std::vector<ConcreteGenericCall>&
{
    return m_ConcreteGenericCalls;
}
auto Checker::GenericEdges() const -> const std::vector<Checker::GenericCallEdge>&
{
    return m_GenericCallEdges;
}
namespace
{
// The semantic phases of check(), in order. Each walks every unit (declaration order or
// dependency order) before the next starts.
class Phases
{
    Program& m_Program;
    const PassReport* m_Report;
    const SemanticOptions k_Options;
    bool m_Executable;
    const PhaseUnits k_PhaseUnits;
    LexicalBinders m_LexicalBinders;
    std::vector<std::unique_ptr<Checker>> m_Checkers;
    DeclarationRecovery m_Recovery;
    CSymbolTable m_CSymbols;
    bool m_Aborted = false;

public:
    [[nodiscard]]
    auto Aborted() const noexcept -> bool
    {
        return m_Aborted || m_Recovery.Stopped();
    }
    [[nodiscard]]
    auto StoppedBail() const noexcept -> SemaBailKind
    {
        return m_Recovery.StoppedBail();
    }
    void Propagate()
    {
        m_Recovery.Propagate(m_Program);
    }
    Phases(Program& program, bool executable, CheckScope scope, SemanticOptions options, const PassReport* report)
        : m_Program(program), m_Report(report), k_Options(options), m_Executable(executable),
          k_PhaseUnits(program, scope), m_Checkers(program.m_Units.size())
    {
        program.m_ExecutableBuild = executable;
    }
    void Prepare()
    {
        PrepareCheck(m_Program, k_PhaseUnits);
    }
    void Declare()
    {
        DeclareProgram(m_Program, k_PhaseUnits, m_Recovery, m_LexicalBinders, m_CSymbols);
    }
    // Constants first (dependencies first): field, parameter and result array lengths may name
    // them. Each unit's checker keeps its constant bindings for the body pass.
    void Constants()
    {
        m_Program.m_CheckingPhase = Program::k_PhaseConstants;
        for (size_t const k_Index : k_PhaseUnits.DependencyOrder())
        {
            const ScopedUnitVisit k_Visiting(m_Program, m_Program.m_Units[k_Index].get());
            auto& unit = *m_Program.m_Units[k_Index];
            m_Checkers[k_Index] = std::make_unique<Checker>(m_Program, unit, k_Options, m_Report);
            m_Checkers[k_Index]->RegisterFunctions();
            if (m_Checkers[k_Index]->Aborted())
            {
                m_Aborted = true;
                return;
            }
            m_Checkers[k_Index]->Constants();
            if (m_Checkers[k_Index]->Aborted())
            {
                m_Aborted = true;
                return;
            }
        }
    }
    // D671: const items holding a layout query, once struct fields and instances resolve.
    void LayoutConstants()
    {
        m_Program.m_CheckingPhase = Program::k_PhaseOther;
        for (size_t const k_Index : k_PhaseUnits.DependencyOrder())
        {
            const ScopedUnitVisit k_Visiting(m_Program, m_Program.m_Units[k_Index].get());
            if (m_Checkers[k_Index])
            {
                m_Checkers[k_Index]->LayoutConstants();
                if (m_Checkers[k_Index]->Aborted())
                {
                    m_Aborted = true;
                    return;
                }
            }
        }
    }
    // Resolve all signatures before bodies, including forward-declared value types.
    void Signatures()
    {
        m_Program.m_CheckingPhase = Program::k_PhaseSignatures;
        BeginSignatureBounds(m_Program);
        ResolveTemplateBounds(m_Program, k_PhaseUnits, m_Recovery);
        if (Aborted())
        {
            return;
        }
        // RF2.d.7 (F-048): module aliases resolve after the template bounds above (dependencies
        // first, as constants did).
        for (size_t const k_Index : k_PhaseUnits.DependencyOrder())
        {
            const ScopedUnitVisit k_Visiting(m_Program, m_Program.m_Units[k_Index].get());
            if (m_Checkers[k_Index])
            {
                if (const auto k_Bail = ResolveModuleAliases(m_Program, *m_Program.m_Units[k_Index]);
                    k_Bail != SemaBailKind::None)
                {
                    m_Recovery.Stop(k_Bail);
                    return;
                }
            }
        }
        ResolveLayoutDirectives(m_Program, k_PhaseUnits, m_Recovery);
        if (Aborted())
        {
            return;
        }
        // Edition 3 (§3.2, C04-C07): resolve parent edges, enforce visibility/privacy,
        // detect cycles, and flatten vtable slots before nominal signature bound checks.
        ResolveInterfaceParents(m_Program, k_PhaseUnits, m_Recovery);
        if (Aborted())
        {
            return;
        }
        ResolveNominalSignatures(m_Program, k_PhaseUnits, m_Recovery);
        if (Aborted())
        {
            return;
        }
        ResolveInterfaceSignatures(m_Program, k_PhaseUnits, m_Recovery, m_Requirements);
        if (Aborted())
        {
            return;
        }
        for (size_t const k_Index : k_PhaseUnits.DeclarationOrder())
        {
            const ScopedUnitVisit k_Visiting(m_Program, m_Program.m_Units[k_Index].get());
            auto const& unit = m_Program.m_Units[k_Index];
            ResolveFunctionSignatures(m_Program, *unit, m_Recovery, m_LexicalBinders, m_Checkers[k_Index] != nullptr);
            if (Aborted())
            {
                return;
            }
            if (m_Checkers[k_Index])
            {
                ResolveGlobalSignatures(m_Program, *unit, k_Index, m_Recovery, m_CSymbols,
                                        m_Checkers[k_Index]->Symbols());
                if (Aborted())
                {
                    return;
                }
            }
        }
        // Conformances (including default-body method synthesis) run after every unit's
        // function and default-body template signatures are resolved.
        for (size_t const k_Index : k_PhaseUnits.DeclarationOrder())
        {
            const ScopedUnitVisit k_Visiting(m_Program, m_Program.m_Units[k_Index].get());
            auto const& unit = m_Program.m_Units[k_Index];
            Source* operationSource = m_Checkers[k_Index] ? unit->m_Source : nullptr;
            m_Registration.Register(*unit, operationSource);
            if (Aborted())
            {
                return;
            }
        }
        if (const auto k_Bail = m_AssociatedChecks.CheckBounds(m_Program); k_Bail != SemaBailKind::None)
        {
            m_Recovery.Stop(k_Bail);
            return;
        }
        if (const auto k_Bail = m_CSymbols.CheckSignatures(); k_Bail != SemaBailKind::None)
        {
            m_Recovery.Stop(k_Bail);
            return;
        }
        {
            const Function* seenPanicHook = nullptr;
            for (size_t const k_Index : k_PhaseUnits.DeclarationOrder())
            {
                auto const& unit = *m_Program.m_Units[k_Index];
                for (const auto& f : unit.m_Module.m_Functions)
                {
                    if (f.m_PanicHook)
                    {
                        if (seenPanicHook)
                        {
                            (void)FailNonThrowing(*unit.m_Source, "E0810",
                                                  "only one @runtime::panic function is allowed per program", f.m_Span);
                            m_Aborted = true;
                            return;
                        }
                        seenPanicHook = &f;
                    }
                }
            }
        }
        // HX1.4: `import m::NAME` of a static, once every static has its type (units above run
        // in index order, not dependency order).
        for (size_t const k_Index : k_PhaseUnits.DeclarationOrder())
        {
            auto& unit = *m_Program.m_Units[k_Index];
            const ScopedUnitVisit k_Visiting(m_Program, &unit);
            if (m_Checkers[k_Index])
            {
                if (const auto k_Bail = BindImportedStatics(m_Program, unit, m_Checkers[k_Index]->Symbols());
                    k_Bail != SemaBailKind::None)
                {
                    m_Recovery.Stop(k_Bail);
                    return;
                }
            }
        }
        if (const auto k_Bail = ResolvePendingSignatureBounds(m_Program); k_Bail != SemaBailKind::None)
        {
            m_Recovery.Stop(k_Bail);
            return;
        }
    }
    RequirementMatcher m_Requirements{m_Program};
    AssociatedChecks m_AssociatedChecks;
    std::vector<DefaultConformanceUse> m_DefaultConformanceUses;
    ConformanceRegistration m_Registration{m_Program, m_Recovery, m_Requirements, m_AssociatedChecks,
                                           m_DefaultConformanceUses};

    void Layouts()
    {
        CheckLayouts(m_Program, k_PhaseUnits, m_Recovery, ActiveWorkerLayouts());
    }
    void Traits()
    {
        CheckTraits(m_Program, k_PhaseUnits, m_Recovery, k_Options.m_PreviewCapabilityPromises,
                    [&](size_t index)
                    {
                        DistinctTypeRangeChecks rangeChecks;
                        if (m_Checkers[index])
                        {
                            auto& checker = *m_Checkers[index];
                            rangeChecks.m_CEnumRanges = [&](const Structure& s)
                            {
                                checker.CEnumRanges(s);
                            };
                            rangeChecks.m_BackedEnumRanges = [&](Enumeration& e)
                            {
                                checker.BackedEnumRanges(e);
                            };
                        }
                        return rangeChecks;
                    });
    }
    void AnnotationsDeclare()
    {
        CheckAnnotationDeclarations(m_Program, k_PhaseUnits, m_Recovery);
    }
    [[nodiscard]]
    auto Bodies(CheckIndex& checkScope, BodyCheckRunStats& totalStats) -> std::expected<void, SummaryStale>
    {
        return Checker::ScheduleBodies(m_Program, k_PhaseUnits, m_Checkers, m_Recovery, m_AssociatedChecks,
                                       m_DefaultConformanceUses, checkScope, totalStats, m_Report, m_Executable);
    }
};

void RunPhases(Program& program, bool executable, CheckScope scope, BodyCheckRunStats* stats, const PassReport* report)
{
    ClearThreadBail();
    if (stats)
    {
        *stats = {};
    }
    if (program.m_Units.empty())
    {
        program.m_PhasesComplete = false;
        return;
    }
    const bool k_RootOnly = scope == CheckScope::RootOnly;
    // Every unit keeps checking after an error (D201); its diagnostics reach the entry source
    // once, in report order, so the first is the one a stop-at-first checker would report (D202).
    auto& root = *program.m_Units[0]->m_Source;
    const size_t k_RootStart = root.m_Diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.m_Units.size());
    for (const auto& unit : program.m_Units)
    {
        starts.emplace_back(unit->m_Source, unit->m_Source->m_Diagnostics.size());
    }
    program.m_PhasesComplete = false;
    CheckIndex checkScope(program);
    Phases phases(program, executable, scope, ReadSemanticOptions(program.m_BodySummaries != nullptr), report);
    // Whatever stops the check, the type names it spelled count (a full check's for every
    // recheck after it, D243),
    // and later resolutions (navigation, borrows) belong to no phase (D242).
    struct Spent
    {
        Program& m_Program;
        bool m_Counting = false;
        bool m_RootOnly = false;
        ~Spent()
        {
            if (m_Counting)
            {
                m_Program.m_TypeNameBytesSpent = TypeNamesSpent(m_Program);
                if (!m_RootOnly)
                {
                    m_Program.m_TypeNameBytesFull = m_Program.m_TypeNameBytesSpent;
                }
            }
            m_Program.m_CheckingPhase = Program::k_PhaseOther;
            m_Program.m_RootRechecking = false;
        }
    } spent{program, false, k_RootOnly};
    bool stopped = false;
    // P2 a0: --timings splits resolve_and_typecheck per phase (no-op without a report).
    const auto* progress = report ? report->m_Progress : nullptr;
    auto* stages = report ? report->m_Stages : nullptr;
    const auto k_Timed = [progress, stages](const char* name, auto&& phase)
    {
        // No clock, timer object or key allocation for an unobserved check.
        std::optional<StageTimer> timer;
        if (stages)
        {
            timer.emplace(stages, std::string("resolve_and_typecheck.") + name);
        }
        if (progress)
        {
            progress->Phase(name);
        }
        phase();
    };
    const PassScope k_Stage(progress, AnalysisPass::Check, program.m_Units.size());
    k_Timed("prepare",
            [&]
            {
                phases.Prepare();
            });
    spent.m_Counting = true;
    k_Timed("declare",
            [&]
            {
                phases.Declare();
            });
    stopped = phases.Aborted();
    if (!stopped)
    {
        k_Timed("constants",
                [&]
                {
                    phases.Constants();
                });
        stopped = phases.Aborted();
    }
    if (!stopped)
    {
        k_Timed("signatures",
                [&]
                {
                    phases.Signatures();
                });
        stopped = phases.Aborted();
    }
    if (!stopped)
    {
        k_Timed("layout_constants",
                [&]
                {
                    phases.LayoutConstants();
                });
        stopped = phases.Aborted();
    }
    if (!stopped)
    {
        k_Timed("layouts",
                [&]
                {
                    phases.Layouts();
                });
        stopped = phases.Aborted();
    }
    if (!stopped)
    {
        k_Timed("propagate",
                [&]
                {
                    phases.Propagate();
                });
        stopped = phases.Aborted();
    }
    if (!stopped)
    {
        k_Timed("traits",
                [&]
                {
                    phases.Traits();
                });
        stopped = phases.Aborted();
    }
    if (!stopped)
    {
        k_Timed("annotations_declare",
                [&]
                {
                    phases.AnnotationsDeclare();
                });
        stopped = phases.Aborted();
    }
    if (!stopped)
    {
        std::expected<void, SummaryStale> bodiesRes;
        k_Timed("bodies",
                [&]
                {
                    BodyCheckRunStats local;
                    bodiesRes = phases.Bodies(checkScope, stats ? *stats : local);
                });
        if (!bodiesRes)
        {
            if (CurrentThreadBail() != ThreadBailKind::Cancelled)
            {
                ClearThreadBail();
            }
            return;
        }
        stopped = phases.Aborted();
        if (!stopped)
        {
            k_Timed("surfaces",
                    [&]
                    {
                        if (const auto k_Collected = CollectConsumedSurfaces(program); !k_Collected)
                        {
                            std::fprintf(stderr, "internal error: %s\n", k_Collected.error().c_str());
                            std::fflush(stderr);
                            std::abort();
                        }
                    });
            program.m_PhasesComplete = true;
        }
    }
    k_Timed("diagnostics",
            [&]
            {
                MergeDiagnostics(root, k_RootStart, starts);
                SpellItemPaths(program, root, k_RootStart);
            });
    if (phases.StoppedBail() == ThreadBailKind::Cancelled || CurrentThreadBail() == ThreadBailKind::Cancelled)
    {
        RecordThreadCancelled();
    }
    else if (stopped || root.m_Diagnostics.size() > k_RootStart)
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
    else
    {
        ClearThreadBail();
    }
}
} // namespace
void Check(Program& program, bool executable, BodyCheckRunStats* stats, const PassReport* report)
{
    program.m_BorrowsChecked = false;
    RunPhases(program, executable, CheckScope::Full, stats, report);
}
void CheckPackageForSnapshot(Program& program, const PassReport* report)
{
    program.m_BorrowsChecked = false;
    RunPhases(program, false, CheckScope::DependencySnapshot, nullptr, report);
}
void RecheckRoot(Program& program, bool executable, bool& needsFull, const PassReport* report)
{
    needsFull = false;
    const auto k_Reclaimed = [&]
    {
        if (program.m_ReclaimFailed || program.m_SnapshotReclaimFailed)
        {
            return false;
        }
        return std::none_of(program.m_ResultShapes.begin(), program.m_ResultShapes.end(),
                            [](const auto& shape)
                            {
                                return shape->m_Reclaim;
                            });
    };
    const bool k_Forgot = std::exchange(program.m_InstancesForgotten, false);
    RunPhases(program, executable, CheckScope::RootOnly, nullptr, report);
    needsFull = k_Forgot || !k_Reclaimed();
}

auto CheckDirtyBodies(Program& program, StagedBodies& edits, const std::vector<std::size_t>& orderedDirty,
                      bool executable, const PassReport* report) -> BodyCheckStatus
{
    ClearThreadBail();
    const CheckIndex k_CheckScope(program, CheckIndex::Start::Bodies);

    ResetTypeInterning();
    program.m_ExecutableBuild = executable;
    program.m_CheckingPhase = Program::k_PhaseBodies;
    program.m_TypeNameBudget = edits.m_TypeNameBudget;
    program.m_AliasResultBudget = edits.m_AliasResultBudget;
    program.m_TypeNameBytesPrior = program.m_TypeNameBytesFull;
    program.m_TypeNameBytesStart = InternedTypeNameBytes();
    if (!program.m_NominalContainsArray)
    {
        program.m_NominalContainsArray = std::make_unique<StringUnorderedMap<bool>>();
        program.m_NominalContainsArray->reserve(program.m_Structures->size() + program.m_Enumerations->size());
    }
    // Ensure every unit's constant and alias indexes are initialized.
    for (const auto& uptr : program.m_Units)
    {
        auto& m = uptr->m_Module;
        if (!m.m_ConstantIndex)
        {
            m.m_ConstantIndex = std::make_unique<StringUnorderedMap<size_t>>();
            m.m_ConstantIndex->reserve(m.m_Constants.size());
            for (size_t i = 0; i < m.m_Constants.size(); ++i)
            {
                if (!m.m_Constants[i].m_Poisoned)
                {
                    (*m.m_ConstantIndex)[m.m_Constants[i].m_Name] = i;
                }
            }
        }
        if (!m.m_AliasIndex)
        {
            m.m_AliasIndex = std::make_unique<StringUnorderedMap<size_t>>();
            m.m_AliasIndex->reserve(m.m_Aliases.size());
            for (size_t i = 0; i < m.m_Aliases.size(); ++i)
            {
                if (!m.m_Aliases[i].m_Poisoned)
                {
                    (*m.m_AliasIndex)[m.m_Aliases[i].m_Name] = i;
                }
            }
        }
    }
    struct PhaseGuard
    {
        Program& m_P;
        ~PhaseGuard()
        {
            m_P.m_TypeNameBytesSpent = TypeNamesSpent(m_P);
            m_P.m_CheckingPhase = Program::k_PhaseOther;
            m_P.m_CheckingUnit = nullptr;
            m_P.m_RootRechecking = false;
        }
    } const k_PhaseGuard{program};

    std::vector<std::unique_ptr<Checker>> dirtyCheckers;
    dirtyCheckers.reserve(orderedDirty.size());
    const auto k_Options = ReadSemanticOptions(program.m_BodySummaries != nullptr);
    const auto k_ClearNonCancelled = []() noexcept
    {
        if (CurrentThreadBail() != ThreadBailKind::Cancelled)
        {
            ClearThreadBail();
        }
    };
    for (const size_t k_U : orderedDirty)
    {
        auto& unit = *program.m_Units[k_U];
        auto& parsedDirty = edits.m_Parsed[edits.m_ParsedPos.at(k_U)];
        const ScopedUnitVisit k_Visiting(program, &unit, EnsureArena(parsedDirty.m_Module).get());
        auto checker = std::make_unique<Checker>(program, unit, k_Options, report);
        checker->PrepareForBodyRecheck();
        const auto& repl = parsedDirty.m_ReplaceableFns;
        for (const size_t k_Fi : repl)
        {
            checker->CheckPlainBody(unit.m_Module.m_Functions[k_Fi]);
            if (checker->Aborted())
            {
                k_ClearNonCancelled();
                return BodyCheckStatus::Stopped;
            }
        }
        dirtyCheckers.push_back(std::move(checker));
    }
    for (const auto& checker : dirtyCheckers)
    {
        checker->CheckVoidCalls();
        if (checker->Aborted())
        {
            k_ClearNonCancelled();
            return BodyCheckStatus::Stopped;
        }
    }
    std::vector<std::span<const ConcreteGenericCall>> dirtyCalls;
    dirtyCalls.reserve(dirtyCheckers.size());
    for (const auto& ch : dirtyCheckers)
    {
        if (ch)
        {
            dirtyCalls.emplace_back(ch->ConcreteCalls());
        }
    }
    if (CheckDirtyDeferredObligations(program, dirtyCalls) != SemaBailKind::None)
    {
        k_ClearNonCancelled();
        return BodyCheckStatus::Stopped;
    }
    k_ClearNonCancelled();
    return BodyCheckStatus::Completed;
}

namespace
{
auto ReceiverViewStruct(const Program& program, const Type& type) -> const Structure*
{
    if (!program.m_Structures || type.m_Form != Type::Form::Named)
    {
        return nullptr;
    }
    const std::string& full = type.m_Name.Str();
    if (const auto k_Found = program.m_Structures->find(full); k_Found != program.m_Structures->end())
    {
        return k_Found->second;
    }
    if (const size_t k_Lt = full.find('<'); k_Lt != std::string::npos)
    {
        if (const auto k_Found = program.m_Structures->find(full.substr(0, k_Lt));
            k_Found != program.m_Structures->end())
        {
            return k_Found->second;
        }
    }
    return nullptr;
}
void InsertReceiverViewEntry(std::vector<ReceiverViewEntry>& entries, ReceiverViewEntry entry)
{
    for (const auto& existing : entries)
    {
        if (existing.m_FieldIndices.size() <= entry.m_FieldIndices.size() &&
            std::equal(existing.m_FieldIndices.begin(), existing.m_FieldIndices.end(), entry.m_FieldIndices.begin()) &&
            (existing.m_Exclusive || !entry.m_Exclusive))
        {
            return;
        }
    }
    std::vector<ReceiverViewEntry> kept;
    kept.reserve(entries.size() + 1);
    bool merged = false;
    for (auto& existing : entries)
    {
        if (existing.m_FieldIndices == entry.m_FieldIndices)
        {
            existing.m_Exclusive = existing.m_Exclusive || entry.m_Exclusive;
            kept.push_back(std::move(existing));
            merged = true;
            continue;
        }
        if (entry.m_FieldIndices.size() < existing.m_FieldIndices.size() &&
            std::equal(entry.m_FieldIndices.begin(), entry.m_FieldIndices.end(), existing.m_FieldIndices.begin()) &&
            (entry.m_Exclusive || !existing.m_Exclusive))
        {
            continue;
        }
        kept.push_back(std::move(existing));
    }
    if (!merged)
    {
        kept.push_back(std::move(entry));
    }
    entries = std::move(kept);
}
} // namespace
namespace
{
auto ResolveReceiverViewNonthrowing(Source& source, const Program& program, Function& f) -> SemaBailKind
{
    f.m_ExportedReceiverView = {};
    if (!f.m_ReceiverViewWritten)
    {
        return SemaBailKind::None;
    }
    if (f.m_CAbi == Function::CAbi::Extern || !f.m_DestructorTarget.empty() || f.m_AsyncFunction || f.m_Closure)
    {
        return FailNonThrowing(source, "E0102", "this function kind cannot declare a field-scoped receiver view",
                               f.m_ReceiverViewSpan);
    }
    if (!f.m_Receiver || f.m_Parameters.empty() || !f.m_Parameters[0].m_Type.Reference() ||
        !f.m_Parameters[0].m_Type.m_Element)
    {
        return FailNonThrowing(source, "E0201",
                               "a field-scoped receiver view `.{..}` requires a method with `self: &T` or "
                               "`self: &mut T`",
                               f.m_ReceiverViewSpan);
    }
    const Structure* rootStruct = ReceiverViewStruct(program, *f.m_Parameters[0].m_Type.m_Element);
    if (!rootStruct)
    {
        return FailNonThrowing(source, "E0102", "a field-scoped receiver view `.{..}` requires a struct receiver",
                               f.m_ReceiverViewSpan);
    }
    if (rootStruct->m_CUnion || rootStruct->m_COpaque || rootStruct->m_CEnum || rootStruct->m_RefStruct)
    {
        return FailNonThrowing(source, "E0102",
                               rootStruct->m_RefStruct
                                   ? "a field-scoped receiver view is not supported on a `ref struct`"
                                   : "cannot scope fields on a union or opaque type",
                               f.m_ReceiverViewSpan);
    }
    const bool k_SharedSelf = f.m_Parameters[0].m_Type.m_Form == Type::Form::SharedReference;
    ReceiverView resolved;
    resolved.m_Active = true;
    for (const std::string& raw : f.m_ReceiverViewEntries)
    {
        const size_t k_Colon = raw.find(':');
        const bool k_Excl = k_Colon != std::string::npos && raw.substr(0, k_Colon) == "mut";
        if (k_SharedSelf && k_Excl)
        {
            return FailNonThrowing(source, "E0201",
                                   "cannot request exclusive field access in a shared '&T.{...}' receiver view",
                                   f.m_ReceiverViewSpan);
        }
        const std::string k_PathStr = k_Colon != std::string::npos ? raw.substr(k_Colon + 1) : raw;
        ReceiverViewEntry entry;
        entry.m_Exclusive = k_Excl;
        entry.m_Span = f.m_ReceiverViewSpan;
        const Structure* current = rootStruct;
        size_t pos = 0;
        while (pos < k_PathStr.size())
        {
            const size_t k_Dot = k_PathStr.find('.', pos);
            const std::string k_Seg =
                k_Dot == std::string::npos ? k_PathStr.substr(pos) : k_PathStr.substr(pos, k_Dot - pos);
            const bool k_Last = k_Dot == std::string::npos;
            size_t foundIdx = SIZE_MAX;
            const Field* foundField = nullptr;
            for (size_t fi = 0; fi < current->m_Fields.size(); ++fi)
            {
                if (current->m_Fields[fi].m_Name == k_Seg)
                {
                    foundIdx = fi;
                    foundField = &current->m_Fields[fi];
                    break;
                }
            }
            if (!foundField)
            {
                return FailNonThrowing(source, "E0100", "type '" + current->m_Name + "' has no field '" + k_Seg + "'",
                                       f.m_ReceiverViewSpan);
            }
            entry.m_FieldNames.push_back(k_Seg);
            entry.m_FieldIndices.push_back(foundIdx);
            if (!k_Last)
            {
                const Structure* next = ReceiverViewStruct(program, foundField->m_Type);
                if (!next || next->m_CUnion || next->m_COpaque)
                {
                    return FailNonThrowing(source, "E0102", "cannot traverse field '" + k_Seg + "' in a receiver view",
                                           f.m_ReceiverViewSpan);
                }
                current = next;
                pos = k_Dot + 1;
            }
            else
            {
                break;
            }
        }
        InsertReceiverViewEntry(resolved.m_Entries, std::move(entry));
    }
    f.m_ExportedReceiverView = std::move(resolved);
    return SemaBailKind::None;
}
} // namespace
void ResolveReceiverView(Source& source, const Program& program, Function& f)
{
    (void)ResolveReceiverViewNonthrowing(source, program, f);
}
auto FormatReceiverView(const Program& program, const Function& f, const ReceiverView& view) -> std::string
{
    if (!view.m_Active)
    {
        return {};
    }
    const Structure* root = nullptr;
    bool mutSelf = false;
    if (!f.m_Parameters.empty())
    {
        mutSelf = f.m_Parameters[0].m_Type.m_Form == Type::Form::MutableReference;
        if (f.m_Parameters[0].m_Type.m_Element)
        {
            root = ReceiverViewStruct(program, *f.m_Parameters[0].m_Type.m_Element);
        }
    }
    std::string out = ".{";
    for (size_t i = 0; i < view.m_Entries.size(); ++i)
    {
        if (i > 0)
        {
            out += ", ";
        }
        const auto& entry = view.m_Entries[i];
        if (mutSelf && !entry.m_Exclusive)
        {
            out += '&';
        }
        if (!entry.m_FieldNames.empty())
        {
            for (size_t k = 0; k < entry.m_FieldNames.size(); ++k)
            {
                if (k > 0)
                {
                    out += '.';
                }
                out += entry.m_FieldNames[k];
            }
            continue;
        }
        const Structure* cur = root;
        for (size_t k = 0; k < entry.m_FieldIndices.size(); ++k)
        {
            if (k > 0)
            {
                out += '.';
            }
            const size_t k_Idx = entry.m_FieldIndices[k];
            if (!cur || k_Idx >= cur->m_Fields.size())
            {
                out += '?';
                cur = nullptr;
            }
            else
            {
                out += cur->m_Fields[k_Idx].m_Name;
                cur = ReceiverViewStruct(program, cur->m_Fields[k_Idx].m_Type);
            }
        }
    }
    out += '}';
    return out;
}
auto CollectConsumedSurfaces(const Program& program) -> std::expected<void, std::string>
{
    return Surface::CollectDependencies(program,
                                        [](const Program& checked, size_t unit)
                                        {
                                            return checked.m_BodySummaries && checked.m_BodySummaries->Skips(unit);
                                        });
}

auto ResolveTypeReference(Program& program, size_t unitIndex, const std::string& name) -> std::optional<SymbolReference>
{
    if (!program.m_Structures || !program.m_Enumerations || unitIndex >= program.m_Units.size())
    {
        return {};
    }
    auto& unit = *program.m_Units[unitIndex];
    auto& diagnostics = unit.m_Source->m_Diagnostics;
    const auto k_Preserved = diagnostics.size();
    // An editor query is not a spelled use: it must not spend the program's result budget, or
    // enough hovers would push later lookups over it.
    // A navigation lookup also reaches poisoned types (D224): poison gates checking only.
    struct BudgetRestore
    {
        Program& m_Program;
        size_t m_Spent;
        size_t m_RootSpent;
        ~BudgetRestore()
        {
            m_Program.m_AliasResultPositions = m_Spent;
            m_Program.m_RootResultPositions = m_RootSpent;
            m_Program.m_Navigating = false;
        }
    };
    const BudgetRestore k_Restore{program, program.m_AliasResultPositions, program.m_RootResultPositions};
    program.m_Navigating = true;
    const ThreadBailKind k_SavedBail = CurrentThreadBail();
    ClearThreadBail();
    struct BailRestore
    {
        ThreadBailKind m_Saved;
        ~BailRestore()
        {
            if (CurrentThreadBail() != ThreadBailKind::Cancelled)
            {
                SetThreadBail(m_Saved);
            }
        }
    };
    const BailRestore k_BailRestore{k_SavedBail};
    // A name that spells a type alias navigates to the alias, not through it to its target
    // (R3b.4). Only an alias checking resolved: this never resolves one (see above).
    if (const auto k_Found = FindVisibleAlias(program, unit, name); k_Found && k_Found->m_Alias.m_Resolved)
    {
        return Describe(k_Found->m_Owner, k_Found->m_Alias);
    }
    const auto k_Type = ResolveType(program, unit, Type{name}, {0, 0});
    if (const ThreadBailKind k_Bail = CurrentThreadBail(); k_Bail != ThreadBailKind::None)
    {
        if (k_Bail == ThreadBailKind::Stop)
        {
            diagnostics.erase(diagnostics.begin() + static_cast<std::ptrdiff_t>(k_Preserved), diagnostics.end());
        }
        return {};
    }
    if (k_Type.m_Form != Type::Form::Named)
    {
        return {};
    }
    auto const k_Owner = [&](const std::string& moduleName) -> const Unit*
    {
        for (const auto& candidate : program.m_Units)
        {
            if (candidate->m_Module.m_Name == moduleName)
            {
                return candidate.get();
            }
        }
        return nullptr;
    };
    if (auto const k_Found = program.m_Structures->find(k_Type.m_Name); k_Found != program.m_Structures->end())
    {
        if (const auto* defining = k_Owner(k_Found->second->m_ModuleName))
        {
            return Describe(*defining, *k_Found->second);
        }
    }
    if (auto const k_Found = program.m_Enumerations->find(k_Type.m_Name);
        k_Found != program.m_Enumerations->end() && k_Found->second->m_Type.m_Form == Type::Form::Named)
    {
        if (const auto* defining = k_Owner(k_Found->second->m_ModuleName))
        {
            return Describe(*defining, *k_Found->second);
        }
    }
    return {};
}
} // namespace Agni
