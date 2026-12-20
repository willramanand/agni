#include "sema/CheckerInternal.hpp"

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

namespace Agni {
// Non-replayable body effect (e.g. Closure) that still taints plain functions conservatively.
void RecordBodyEffect(Program& program, SummaryEffect effect) {
    if (auto* ctx = g_ActiveBodyCtx) {
        if (ctx->m_ReplayingEffects) {
            return;
        }
        ++ctx->m_NonReplayableEffects;
        if (ctx->m_TraceEffects) {
            ctx->m_ActiveEffects.Add(effect);
        }
        return;
    }
    if (auto* summaries = program.m_BodySummaries; summaries && summaries->m_ReplayingEffects) {
        return;
    }
    ++program.m_BodyEffects;
    if (auto* summaries = program.m_BodySummaries; summaries && summaries->m_Trace) {
        summaries->m_ActiveEffects.Add(effect);
    }
}
// P2 b4: grows whenever a body check adds program-wide state (every registry a body may add to).
// Memos are left out: they hold the same answer whoever fills them.
uint64_t RegistryEffectMark(const Program& program) {
    uint64_t mark = 0;
    mark += program.m_Structures ? program.m_Structures->size() : 0;
    mark += program.m_Enumerations ? program.m_Enumerations->size() : 0;
    mark += program.m_Conformances.size() + program.m_AssociatedTypes.size() +
            program.m_AssociatedConsts.size() + program.m_ConformanceMethods.size() +
            program.m_ConformanceHomes.size() + program.m_ConformanceConditions.size() +
            program.m_SealedMethods.size() + program.m_InstanceBoundChecks.size() +
            program.m_AliasBoundChecks.size() + program.m_DeferredCopy.size() +
            program.m_DeferredBounds.size() + program.m_DeferredStorage.size() +
            program.m_UnsettledInstances.size() + program.m_ResultShapes.size() +
            program.m_ClosureEnvironments.size() + program.m_AsyncPolls.size() +
            program.m_StructureInstances.size() + program.m_EnumerationInstances.size() +
            program.m_TupleStructures.size() + program.m_ConstFunctions.size();
    return mark;
}

EffectCaptureScope::EffectCaptureScope(const Program& p) : m_Program(p) {
    if (auto* active = g_ActiveBodyCtx) {
        if (!active->m_RecordingPlain || active->m_ReplayingEffects) {
            return;
        }
        m_Ctx = active;
        m_Entered = true;
        ++m_Ctx->m_EffectScopeDepth;
        return;
    }
    auto* s = p.m_BodySummaries;
    if (!s || !s->m_RecordingPlain || s->m_ReplayingEffects) {
        return;
    }
    m_Summaries = s;
    m_Entered = true;
    if (s->m_EffectScopeDepth == 0) {
        s->m_ScopeEntryReg = RegistryEffectMark(p);
    }
    ++s->m_EffectScopeDepth;
}
// Nested operations contribute to the outer registry delta. Recording
// them again would replay the same effect twice.
std::optional<EffectRecorder> EffectCaptureScope::Recorder() const {
    if (m_Ctx && !m_Ctx->m_CaptureFailed && m_Ctx->m_EffectScopeDepth == 1) {
        return EffectRecorder(m_Program, m_Ctx->m_CurrentPlainFn, m_Ctx->m_CaptureFailed,
                              m_Ctx->m_Result ? &m_Ctx->m_Result->m_Effects : nullptr,
                              m_Ctx->m_TraceEffects ? &m_Ctx->m_ActiveEffects : nullptr);
    }
    if (m_Summaries && !m_Summaries->m_CaptureFailed && m_Summaries->m_EffectScopeDepth == 1) {
        return EffectRecorder(m_Program, m_Summaries->m_CurrentPlainFn, m_Summaries->m_CaptureFailed,
                              &m_Summaries->m_PendingEffects,
                              m_Summaries->m_Trace ? &m_Summaries->m_ActiveEffects : nullptr);
    }
    return std::nullopt;
}
EffectCaptureScope::~EffectCaptureScope() {
    if (!m_Entered) {
        return;
    }
    if (m_Ctx) {
        --m_Ctx->m_EffectScopeDepth;
        return;
    }
    --m_Summaries->m_EffectScopeDepth;
    if (m_Summaries->m_EffectScopeDepth == 0) {
        m_Summaries->m_ScopeRegDelta +=
            RegistryEffectMark(m_Program) - m_Summaries->m_ScopeEntryReg;
    }
}
    Checker::Checker(Program& program, Unit& unit, SemanticOptions options, const PassReport* report)
        : Checker(program, unit, options, *unit.m_Source, nullptr) {
        if (auto* work = report ? report->m_Work.ForUnit(unit.m_ShippedStd) : nullptr) {
            m_BodiesChecked = &work->m_BodiesChecked;
        }
    }
    Checker::Checker(Program& program, Unit& unit, SemanticOptions options, Source& source_override,
            uint64_t* bodies_checked)
        : k_Options(options), m_BodiesChecked(bodies_checked), m_S(source_override),
          m_Module(unit.m_Module), m_Unit(unit), m_Program(program) {}
    void Checker::InitWorkerFrom(Checker& parent) {
        m_Functions = parent.m_Functions;
        m_Scopes.ModuleScope() = parent.m_Scopes.ModuleScope();
        m_CachedReexportHomes = parent.ReexportHomes();
        m_CachedReexportHomesReady = true;
        m_UserAnnotationsChecked = parent.m_UserAnnotationsChecked;
        m_Symbols.InitializeWorkerFrom(parent.m_Symbols);
    }
    bool Checker::FocusedCursor() const noexcept {
        auto* index = m_Program.m_Resolutions;
        return index && index->m_Probing && index->m_ProbeFocus && !m_Program.m_Units.empty() &&
               &m_Unit == m_Program.m_Units[0].get();
    }
    const Function* Checker::CanonicalCurrentFn(const Function* f) const noexcept {
        return (g_ActiveBodyCtx && g_ActiveBodyCtx->m_CanonicalFn) ? g_ActiveBodyCtx->m_CanonicalFn
                                                                  : f;
    }
    // Runs before signatures resolve (units deps first) so array lengths can name constants
    // declared anywhere in a module or in its imports. Forward const-to-const references stay
    // unsupported. Loop 1 (register_functions) runs first, apart, so the types dump can show its
    // diagnostics (P3.4b s8 L4).
    void Checker::RegisterFunctions() {
        for (auto& f : m_Module.m_Functions) {
            // A parser placeholder (D227) registers poisoned: calls to it abort silently.
            if (!f.m_DestructorTarget.empty() || (f.m_Poisoned && !f.m_Placeholder)) {
                continue;
            }
            if (!RecoverNonthrowing(m_S, [&] {
                    // A real function takes a placeholder's name over (D227).
                    // IS1 A6: a qualified member keys by name + qualifier.
                    const auto key = f.m_ConformanceQualifier ? QualifiedMemberName(f) : f.m_Name;
                    if (const auto found = m_Functions.find(key);
                        found != m_Functions.end() && !found->second->m_Placeholder) {
                        FailNonthrowing(m_S, "E0101", "duplicate function '" + key + "'", f.m_Span);
                        return;
                    }
                    // D670: `static_assert` names the assertion in both forms (spec section 13).
                    if (f.m_Name == "static_assert") {
                        FailNonthrowing(m_S, "E0101", "'static_assert' is reserved for static assertions",
                                         f.m_Span);
                        return;
                    }
                    m_Functions[key] = &f;
                })) {
                f.m_Poisoned = true;
            }
            if (Aborted()) {
                break;
            }
        }
    }
    const std::vector<Checker::ConstForReq>& Checker::ConstForReqs() const {
        return m_FnConstForReqs;
    }
    const std::vector<Checker::StaticAssertReq>& Checker::StaticAssertReqs() const {
        return m_FnStaticAssertReqs;
    }
    const std::vector<ConcreteGenericCall>& Checker::ConcreteCalls() const {
        return m_ConcreteGenericCalls;
    }
    const std::vector<Checker::GenericCallEdge>& Checker::GenericEdges() const {
        return m_GenericCallEdges;
    }
namespace {
// The semantic phases of check(), in order. Each walks every unit (declaration order or
// dependency order) before the next starts.
class Phases {
    Program& program;
    const PassReport* report_;
    const SemanticOptions options_;
    bool executable;
    const PhaseUnits phase_units;
    LexicalBinders lexical_binders;
    std::vector<std::unique_ptr<Checker>> checkers;
    DeclarationRecovery recovery_;
    CSymbolTable c_symbols;
    bool aborted_ = false;
  public:
    bool aborted() const noexcept { return aborted_ || recovery_.Stopped(); }
    SemaBailKind stopped_bail() const noexcept { return recovery_.StoppedBail(); }
    void propagate() { recovery_.Propagate(program); }
    Phases(Program& program, bool executable, CheckScope scope, SemanticOptions options,
           const PassReport* report)
        : program(program), report_(report), options_(options), executable(executable),
          phase_units(program, scope),
          checkers(program.m_Units.size()) {
        program.m_ExecutableBuild = executable;
    }
    void prepare() { PrepareCheck(program, phase_units); }
    void declare() {
        DeclareProgram(program, phase_units, recovery_, lexical_binders, c_symbols);
    }
    // Constants first (dependencies first): field, parameter and result array lengths may name
    // them. Each unit's checker keeps its constant bindings for the body pass.
    void constants() {
        program.m_CheckingPhase = Program::k_PhaseConstants;
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.m_Units[index].get());
            auto& unit = *program.m_Units[index];
            checkers[index] = std::make_unique<Checker>(program, unit, options_, report_);
            checkers[index]->RegisterFunctions();
            if (checkers[index]->Aborted()) {
                aborted_ = true;
                return;
            }
            checkers[index]->Constants();
            if (checkers[index]->Aborted()) {
                aborted_ = true;
                return;
            }
        }
    }
    // D671: const items holding a layout query, once struct fields and instances resolve.
    void layout_constants() {
        program.m_CheckingPhase = Program::k_PhaseOther;
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.m_Units[index].get());
            if (checkers[index]) {
                checkers[index]->LayoutConstants();
                if (checkers[index]->Aborted()) {
                    aborted_ = true;
                    return;
                }
            }
        }
    }
    // Resolve all signatures before bodies, including forward-declared value types.
    void signatures() {
        program.m_CheckingPhase = Program::k_PhaseSignatures;
        BeginSignatureBounds(program);
        ResolveTemplateBounds(program, phase_units, recovery_);
        if (aborted()) {
            return;
        }
        // RF2.d.7 (F-048): module aliases resolve after the template bounds above (dependencies
        // first, as constants did).
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.m_Units[index].get());
            if (checkers[index]) {
                if (const auto bail = ResolveModuleAliases(program, *program.m_Units[index]);
                    bail != SemaBailKind::None) {
                    recovery_.Stop(bail);
                    return;
                }
            }
        }
        ResolveLayoutDirectives(program, phase_units, recovery_);
        if (aborted()) {
            return;
        }
        ResolveNominalSignatures(program, phase_units, recovery_);
        if (aborted()) {
            return;
        }
        ResolveInterfaceSignatures(program, phase_units, recovery_, requirements_);
        if (aborted()) {
            return;
        }
        for (size_t index : phase_units.DeclarationOrder()) {
            const ScopedUnitVisit visiting(program, program.m_Units[index].get());
            auto& unit = program.m_Units[index];
            ResolveFunctionSignatures(program, *unit, recovery_, lexical_binders, checkers[index] != nullptr);
            if (aborted()) {
                return;
            }
            if (checkers[index]) {
                ResolveGlobalSignatures(program, *unit, index, recovery_, c_symbols, checkers[index]->Symbols());
                if (aborted()) {
                    return;
                }
            }
        }
        // Conformances (including default-body method synthesis) run after every unit's
        // function and default-body template signatures are resolved.
        for (size_t index : phase_units.DeclarationOrder()) {
            const ScopedUnitVisit visiting(program, program.m_Units[index].get());
            auto& unit = program.m_Units[index];
            Source* operationSource = checkers[index] ? unit->m_Source : nullptr;
            registration_.Register(*unit, operationSource);
            if (aborted()) {
                return;
            }
        }
        if (const auto bail = associated_checks_.CheckBounds(program); bail != SemaBailKind::None) {
            recovery_.Stop(bail);
            return;
        }
        if (const auto bail = c_symbols.CheckSignatures(); bail != SemaBailKind::None) {
            recovery_.Stop(bail);
            return;
        }
        {
            const Function* seen_panic_hook = nullptr;
            for (size_t index : phase_units.DeclarationOrder()) {
                auto& unit = *program.m_Units[index];
                for (const auto& f : unit.m_Module.m_Functions) {
                    if (f.m_PanicHook) {
                        if (seen_panic_hook) {
                            (void)FailNonThrowing(
                                *unit.m_Source, "E0810",
                                "only one @runtime::panic function is allowed per program",
                                f.m_Span);
                            aborted_ = true;
                            return;
                        }
                        seen_panic_hook = &f;
                    }
                }
            }
        }
        // HX1.4: `import m::NAME` of a static, once every static has its type (units above run
        // in index order, not dependency order).
        for (size_t index : phase_units.DeclarationOrder()) {
            auto& unit = *program.m_Units[index];
            const ScopedUnitVisit visiting(program, &unit);
            if (checkers[index]) {
                if (const auto bail = BindImportedStatics(program, unit, checkers[index]->Symbols());
                    bail != SemaBailKind::None) {
                    recovery_.Stop(bail);
                    return;
                }
            }
        }
        if (const auto bail = ResolvePendingSignatureBounds(program); bail != SemaBailKind::None) {
            recovery_.Stop(bail);
            return;
        }
    }
    RequirementMatcher requirements_{program};
    AssociatedChecks associated_checks_;
    std::vector<DefaultConformanceUse> default_conformance_uses;
    ConformanceRegistration registration_{program, recovery_, requirements_, associated_checks_,
                                         default_conformance_uses};

    void layouts() {
        CheckLayouts(program, phase_units, recovery_, ActiveWorkerLayouts());
    }
    void traits() {
        CheckTraits(program, phase_units, recovery_, options_.m_PreviewCapabilityPromises,
                    [&](size_t index) {
                        DistinctTypeRangeChecks range_checks;
                        if (checkers[index]) {
                            auto& checker = *checkers[index];
                            range_checks.m_CEnumRanges = [&](const Structure& s) {
                                checker.CEnumRanges(s);
                            };
                            range_checks.m_BackedEnumRanges = [&](Enumeration& e) {
                                checker.BackedEnumRanges(e);
                            };
                        }
                        return range_checks;
                    });
    }
    void annotations_declare() {
        CheckAnnotationDeclarations(program, phase_units, recovery_);
    }
    [[nodiscard]] std::expected<void, SummaryStale> bodies(CheckIndex& check_scope,
                                                           BodyCheckRunStats& total_stats) {
        return Checker::ScheduleBodies(program, phase_units, checkers, recovery_,
                                        associated_checks_, default_conformance_uses, check_scope,
                                        total_stats, report_, executable);
    }
};

void run_phases(Program& program, bool executable, CheckScope scope,
                BodyCheckRunStats* stats, const PassReport* report) {
    ClearThreadBail();
    if (stats) {
        *stats = {};
    }
    const bool root_only = scope == CheckScope::RootOnly;
    // Every unit keeps checking after an error (D201); its diagnostics reach the entry source
    // once, in report order, so the first is the one a stop-at-first checker would report (D202).
    auto& root = *program.m_Units[0]->m_Source;
    const size_t root_start = root.m_Diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.m_Units.size());
    for (const auto& unit : program.m_Units) {
        starts.emplace_back(unit->m_Source, unit->m_Source->m_Diagnostics.size());
    }
    program.m_PhasesComplete = false;
    CheckIndex check_scope(program);
    Phases phases(program, executable, scope, ReadSemanticOptions(program.m_BodySummaries != nullptr),
                  report);
    // Whatever stops the check, the type names it spelled count (a full check's for every
    // recheck after it, D243),
    // and later resolutions (navigation, borrows) belong to no phase (D242).
    struct Spent {
        Program& program;
        bool counting = false;
        bool root_only = false;
        ~Spent() {
            if (counting) {
                program.m_TypeNameBytesSpent = TypeNamesSpent(program);
                if (!root_only) {
                    program.m_TypeNameBytesFull = program.m_TypeNameBytesSpent;
                }
            }
            program.m_CheckingPhase = Program::k_PhaseOther;
            program.m_RootRechecking = false;
        }
    } spent{program, false, root_only};
    bool stopped = false;
    // P2 a0: --timings splits resolve_and_typecheck per phase (no-op without a report).
    const auto* progress = report ? report->m_Progress : nullptr;
    auto* stages = report ? report->m_Stages : nullptr;
    const auto timed = [progress, stages](const char* name, auto&& phase) {
        // No clock, timer object or key allocation for an unobserved check.
        std::optional<StageTimer> timer;
        if (stages) {
            timer.emplace(stages, std::string("resolve_and_typecheck.") + name);
        }
        if (progress) {
            progress->Phase(name);
        }
        phase();
    };
    const PassScope stage(progress, AnalysisPass::Check, program.m_Units.size());
    timed("prepare", [&] { phases.prepare(); });
    spent.counting = true;
    timed("declare", [&] { phases.declare(); });
    stopped = phases.aborted();
    if (!stopped) {
        timed("constants", [&] { phases.constants(); });
        stopped = phases.aborted();
    }
    if (!stopped) {
        timed("signatures", [&] { phases.signatures(); });
        stopped = phases.aborted();
    }
    if (!stopped) {
        timed("layout_constants", [&] { phases.layout_constants(); });
        stopped = phases.aborted();
    }
    if (!stopped) {
        timed("layouts", [&] { phases.layouts(); });
        stopped = phases.aborted();
    }
    if (!stopped) {
        timed("propagate", [&] { phases.propagate(); });
        stopped = phases.aborted();
    }
    if (!stopped) {
        timed("traits", [&] { phases.traits(); });
        stopped = phases.aborted();
    }
    if (!stopped) {
        timed("annotations_declare", [&] { phases.annotations_declare(); });
        stopped = phases.aborted();
    }
    if (!stopped) {
        std::expected<void, SummaryStale> bodies_res;
        timed("bodies", [&] {
            BodyCheckRunStats local;
            bodies_res = phases.bodies(check_scope, stats ? *stats : local);
        });
        if (!bodies_res) {
            if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
                ClearThreadBail();
            }
            return;
        }
        stopped = phases.aborted();
        if (!stopped) {
            if (const auto collected = CollectConsumedSurfaces(program); !collected) {
                std::fprintf(stderr, "internal error: %s\n", collected.error().c_str());
                std::fflush(stderr);
                std::abort();
            }
            program.m_PhasesComplete = true;
        }
    }
    MergeDiagnostics(root, root_start, starts);
    SpellItemPaths(program, root, root_start);
    if (phases.stopped_bail() == ThreadBailKind::Cancelled ||
        CurrentThreadBail() == ThreadBailKind::Cancelled) {
        RecordThreadCancelled();
    } else if (stopped || root.m_Diagnostics.size() > root_start) {
        SetThreadBail(ThreadBailKind::Stop);
    } else {
        ClearThreadBail();
    }
}
} // namespace
void Check(Program& program, bool executable, BodyCheckRunStats* stats, const PassReport* report) {
    program.m_BorrowsChecked = false;
    run_phases(program, executable, CheckScope::Full, stats, report);
}
void CheckPackageForSnapshot(Program& program, const PassReport* report) {
    program.m_BorrowsChecked = false;
    run_phases(program, false, CheckScope::DependencySnapshot, nullptr, report);
}
void RecheckRoot(Program& program, bool executable, bool& needs_full, const PassReport* report) {
    needs_full = false;
    const auto reclaimed = [&] {
        if (program.m_ReclaimFailed || program.m_SnapshotReclaimFailed) {
            return false;
        }
        return std::none_of(program.m_ResultShapes.begin(), program.m_ResultShapes.end(),
                            [](const auto& shape) { return shape->m_Reclaim; });
    };
    const bool forgot = std::exchange(program.m_InstancesForgotten, false);
    run_phases(program, executable, CheckScope::RootOnly, nullptr, report);
    needs_full = forgot || !reclaimed();
}

auto CheckDirtyBodies(Program& program, StagedBodies& edits,
                      const std::vector<std::size_t>& orderedDirty, bool executable,
                      const PassReport* report) -> BodyCheckStatus {
    ClearThreadBail();
    const CheckIndex check_scope(program, CheckIndex::Start::Bodies);

    ResetTypeInterning();
    program.m_ExecutableBuild = executable;
    program.m_CheckingPhase = Program::k_PhaseBodies;
    program.m_TypeNameBudget = edits.m_TypeNameBudget;
    program.m_AliasResultBudget = edits.m_AliasResultBudget;
    program.m_TypeNameBytesPrior = program.m_TypeNameBytesFull;
    program.m_TypeNameBytesStart = InternedTypeNameBytes();
    if (!program.m_NominalContainsArray) {
        program.m_NominalContainsArray = std::make_unique<StringUnorderedMap<bool>>();
        program.m_NominalContainsArray->reserve(program.m_Structures->size() +
                                                program.m_Enumerations->size());
    }
    // Ensure every unit's constant and alias indexes are initialized.
    for (const auto& uptr : program.m_Units) {
        auto& m = uptr->m_Module;
        if (!m.m_ConstantIndex) {
            m.m_ConstantIndex = std::make_unique<StringUnorderedMap<size_t>>();
            m.m_ConstantIndex->reserve(m.m_Constants.size());
            for (size_t i = 0; i < m.m_Constants.size(); ++i) {
                if (!m.m_Constants[i].m_Poisoned) {
                    (*m.m_ConstantIndex)[m.m_Constants[i].m_Name] = i;
                }
            }
        }
        if (!m.m_AliasIndex) {
            m.m_AliasIndex = std::make_unique<StringUnorderedMap<size_t>>();
            m.m_AliasIndex->reserve(m.m_Aliases.size());
            for (size_t i = 0; i < m.m_Aliases.size(); ++i) {
                if (!m.m_Aliases[i].m_Poisoned) {
                    (*m.m_AliasIndex)[m.m_Aliases[i].m_Name] = i;
                }
            }
        }
    }
    struct PhaseGuard {
        Program& p;
        ~PhaseGuard() {
            p.m_TypeNameBytesSpent = TypeNamesSpent(p);
            p.m_CheckingPhase = Program::k_PhaseOther;
            p.m_CheckingUnit = nullptr;
            p.m_RootRechecking = false;
        }
    } const phase_guard{program};

    std::vector<std::unique_ptr<Checker>> dirty_checkers;
    dirty_checkers.reserve(orderedDirty.size());
    const auto options = ReadSemanticOptions(program.m_BodySummaries != nullptr);
    const auto clear_non_cancelled = []() noexcept {
        if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
            ClearThreadBail();
        }
    };
    for (const size_t u : orderedDirty) {
        auto& unit = *program.m_Units[u];
        auto& parsed_dirty = edits.m_Parsed[edits.m_ParsedPos.at(u)];
        const ScopedUnitVisit visiting(program, &unit, EnsureArena(parsed_dirty.m_Module).get());
        auto checker = std::make_unique<Checker>(program, unit, options, report);
        checker->PrepareForBodyRecheck();
        const auto& repl = parsed_dirty.m_ReplaceableFns;
        for (const size_t fi : repl) {
            checker->CheckPlainBody(unit.m_Module.m_Functions[fi]);
            if (checker->Aborted()) {
                clear_non_cancelled();
                return BodyCheckStatus::Stopped;
            }
        }
        dirty_checkers.push_back(std::move(checker));
    }
    for (const auto& checker : dirty_checkers) {
        checker->CheckVoidCalls();
        if (checker->Aborted()) {
            clear_non_cancelled();
            return BodyCheckStatus::Stopped;
        }
    }
    std::vector<std::span<const ConcreteGenericCall>> dirty_calls;
    dirty_calls.reserve(dirty_checkers.size());
    for (const auto& ch : dirty_checkers) {
        if (ch) {
            dirty_calls.push_back(ch->ConcreteCalls());
        }
    }
    if (CheckDirtyDeferredObligations(program, dirty_calls) != SemaBailKind::None) {
        clear_non_cancelled();
        return BodyCheckStatus::Stopped;
    }
    clear_non_cancelled();
    return BodyCheckStatus::Completed;
}

namespace {
const Structure* receiver_view_struct(const Program& program, const Type& type) {
    if (!program.m_Structures || type.m_Form != Type::Form::Named) {
        return nullptr;
    }
    const std::string& full = type.m_Name.Str();
    if (const auto found = program.m_Structures->find(full); found != program.m_Structures->end()) {
        return found->second;
    }
    if (const size_t lt = full.find('<'); lt != std::string::npos) {
        if (const auto found = program.m_Structures->find(full.substr(0, lt));
            found != program.m_Structures->end()) {
            return found->second;
        }
    }
    return nullptr;
}
void insert_receiver_view_entry(std::vector<ReceiverViewEntry>& entries, ReceiverViewEntry entry) {
    for (const auto& existing : entries) {
        if (existing.m_FieldIndices.size() <= entry.m_FieldIndices.size() &&
            std::equal(existing.m_FieldIndices.begin(), existing.m_FieldIndices.end(),
                       entry.m_FieldIndices.begin()) &&
            (existing.m_Exclusive || !entry.m_Exclusive)) {
            return;
        }
    }
    std::vector<ReceiverViewEntry> kept;
    kept.reserve(entries.size() + 1);
    bool merged = false;
    for (auto& existing : entries) {
        if (existing.m_FieldIndices == entry.m_FieldIndices) {
            existing.m_Exclusive = existing.m_Exclusive || entry.m_Exclusive;
            kept.push_back(std::move(existing));
            merged = true;
            continue;
        }
        if (entry.m_FieldIndices.size() < existing.m_FieldIndices.size() &&
            std::equal(entry.m_FieldIndices.begin(), entry.m_FieldIndices.end(),
                       existing.m_FieldIndices.begin()) &&
            (entry.m_Exclusive || !existing.m_Exclusive)) {
            continue;
        }
        kept.push_back(std::move(existing));
    }
    if (!merged) {
        kept.push_back(std::move(entry));
    }
    entries = std::move(kept);
}
} // namespace
namespace {
SemaBailKind resolve_receiver_view_nonthrowing(Source& source, const Program& program, Function& f) {
    f.m_ExportedReceiverView = {};
    if (!f.m_ReceiverViewWritten) {
        return SemaBailKind::None;
    }
    if (f.m_CAbi == Function::CAbi::Extern || !f.m_DestructorTarget.empty() || f.m_AsyncFunction ||
        f.m_Closure) {
        return FailNonThrowing(source, "E0102",
                               "this function kind cannot declare a field-scoped receiver view",
                               f.m_ReceiverViewSpan);
    }
    if (!f.m_Receiver || f.m_Parameters.empty() || !f.m_Parameters[0].m_Type.Reference() ||
        !f.m_Parameters[0].m_Type.m_Element) {
        return FailNonThrowing(
            source, "E0201",
            "a field-scoped receiver view `.{..}` requires a method with `self: &T` or "
            "`self: &mut T`",
            f.m_ReceiverViewSpan);
    }
    const Structure* root_struct = receiver_view_struct(program, *f.m_Parameters[0].m_Type.m_Element);
    if (!root_struct) {
        return FailNonThrowing(source, "E0102",
                               "a field-scoped receiver view `.{..}` requires a struct receiver",
                               f.m_ReceiverViewSpan);
    }
    if (root_struct->m_CUnion || root_struct->m_COpaque || root_struct->m_CEnum ||
        root_struct->m_RefStruct) {
        return FailNonThrowing(source, "E0102",
                               root_struct->m_RefStruct
                                   ? "a field-scoped receiver view is not supported on a `ref struct`"
                                   : "cannot scope fields on a union or opaque type",
                               f.m_ReceiverViewSpan);
    }
    const bool shared_self = f.m_Parameters[0].m_Type.m_Form == Type::Form::SharedReference;
    ReceiverView resolved;
    resolved.m_Active = true;
    for (const std::string& raw : f.m_ReceiverViewEntries) {
        const size_t colon = raw.find(':');
        const bool excl = colon != std::string::npos && raw.substr(0, colon) == "mut";
        if (shared_self && excl) {
            return FailNonThrowing(
                source, "E0201",
                "cannot request exclusive field access in a shared '&T.{...}' receiver view",
                f.m_ReceiverViewSpan);
        }
        const std::string path_str = colon != std::string::npos ? raw.substr(colon + 1) : raw;
        ReceiverViewEntry entry;
        entry.m_Exclusive = excl;
        entry.m_Span = f.m_ReceiverViewSpan;
        const Structure* current = root_struct;
        size_t pos = 0;
        while (pos < path_str.size()) {
            const size_t dot = path_str.find('.', pos);
            const std::string seg =
                dot == std::string::npos ? path_str.substr(pos) : path_str.substr(pos, dot - pos);
            const bool last = dot == std::string::npos;
            size_t found_idx = SIZE_MAX;
            const Field* found_field = nullptr;
            for (size_t fi = 0; fi < current->m_Fields.size(); ++fi) {
                if (current->m_Fields[fi].m_Name == seg) {
                    found_idx = fi;
                    found_field = &current->m_Fields[fi];
                    break;
                }
            }
            if (!found_field) {
                return FailNonThrowing(source, "E0100",
                                       "type '" + current->m_Name + "' has no field '" + seg + "'",
                                       f.m_ReceiverViewSpan);
            }
            entry.m_FieldNames.push_back(seg);
            entry.m_FieldIndices.push_back(found_idx);
            if (!last) {
                const Structure* next = receiver_view_struct(program, found_field->m_Type);
                if (!next || next->m_CUnion || next->m_COpaque) {
                    return FailNonThrowing(source, "E0102",
                                           "cannot traverse field '" + seg + "' in a receiver view",
                                           f.m_ReceiverViewSpan);
                }
                current = next;
                pos = dot + 1;
            } else {
                break;
            }
        }
        insert_receiver_view_entry(resolved.m_Entries, std::move(entry));
    }
    f.m_ExportedReceiverView = std::move(resolved);
    return SemaBailKind::None;
}
} // namespace
void ResolveReceiverView(Source& source, const Program& program, Function& f) {
    (void)resolve_receiver_view_nonthrowing(source, program, f);
}
std::string FormatReceiverView(const Program& program, const Function& f,
                                 const ReceiverView& view) {
    if (!view.m_Active) {
        return {};
    }
    const Structure* root = nullptr;
    bool mut_self = false;
    if (!f.m_Parameters.empty()) {
        mut_self = f.m_Parameters[0].m_Type.m_Form == Type::Form::MutableReference;
        if (f.m_Parameters[0].m_Type.m_Element) {
            root = receiver_view_struct(program, *f.m_Parameters[0].m_Type.m_Element);
        }
    }
    std::string out = ".{";
    for (size_t i = 0; i < view.m_Entries.size(); ++i) {
        if (i > 0) {
            out += ", ";
        }
        const auto& entry = view.m_Entries[i];
        if (mut_self && !entry.m_Exclusive) {
            out += '&';
        }
        if (!entry.m_FieldNames.empty()) {
            for (size_t k = 0; k < entry.m_FieldNames.size(); ++k) {
                if (k > 0) {
                    out += '.';
                }
                out += entry.m_FieldNames[k];
            }
            continue;
        }
        const Structure* cur = root;
        for (size_t k = 0; k < entry.m_FieldIndices.size(); ++k) {
            if (k > 0) {
                out += '.';
            }
            const size_t idx = entry.m_FieldIndices[k];
            if (!cur || idx >= cur->m_Fields.size()) {
                out += '?';
                cur = nullptr;
            } else {
                out += cur->m_Fields[idx].m_Name;
                cur = receiver_view_struct(program, cur->m_Fields[idx].m_Type);
            }
        }
    }
    out += '}';
    return out;
}
std::expected<void, std::string> CollectConsumedSurfaces(const Program& program) {
    return Surface::CollectDependencies(program, [](const Program& checked, size_t unit) {
        return checked.m_BodySummaries && checked.m_BodySummaries->Skips(unit);
    });
}

std::optional<SymbolReference> ResolveTypeReference(Program& program, size_t unit_index,
                                                      const std::string& name) {
    if (!program.m_Structures || !program.m_Enumerations || unit_index >= program.m_Units.size()) {
        return {};
    }
    auto& unit = *program.m_Units[unit_index];
    auto& diagnostics = unit.m_Source->m_Diagnostics;
    const auto preserved = diagnostics.size();
    // An editor query is not a spelled use: it must not spend the program's result budget, or
    // enough hovers would push later lookups over it.
    // A navigation lookup also reaches poisoned types (D224): poison gates checking only.
    struct BudgetRestore {
        Program& program;
        size_t spent, root_spent;
        ~BudgetRestore() {
            program.m_AliasResultPositions = spent;
            program.m_RootResultPositions = root_spent;
            program.m_Navigating = false;
        }
    } restore{program, program.m_AliasResultPositions, program.m_RootResultPositions};
    program.m_Navigating = true;
    const ThreadBailKind saved_bail = CurrentThreadBail();
    ClearThreadBail();
    struct BailRestore {
        ThreadBailKind saved;
        ~BailRestore() {
            if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
                SetThreadBail(saved);
            }
        }
    } bail_restore{saved_bail};
    // A name that spells a type alias navigates to the alias, not through it to its target
    // (R3b.4). Only an alias checking resolved: this never resolves one (see above).
    if (const auto found = FindVisibleAlias(program, unit, name); found && found->m_Alias.m_Resolved) {
        return Describe(found->m_Owner, found->m_Alias);
    }
    const auto type = ResolveType(program, unit, Type{name}, {0, 0});
    if (const ThreadBailKind bail = CurrentThreadBail(); bail != ThreadBailKind::None) {
        if (bail == ThreadBailKind::Stop) {
            diagnostics.erase(diagnostics.begin() + static_cast<std::ptrdiff_t>(preserved),
                              diagnostics.end());
        }
        return {};
    }
    if (type.m_Form != Type::Form::Named) {
        return {};
    }
    auto owner = [&](const std::string& module_name) -> const Unit* {
        for (const auto& candidate : program.m_Units) {
            if (candidate->m_Module.m_Name == module_name) {
                return candidate.get();
            }
        }
        return nullptr;
    };
    if (auto found = program.m_Structures->find(type.m_Name); found != program.m_Structures->end()) {
        if (const auto* defining = owner(found->second->m_ModuleName)) {
            return Describe(*defining, *found->second);
        }
    }
    if (auto found = program.m_Enumerations->find(type.m_Name);
        found != program.m_Enumerations->end() && found->second->m_Type.m_Form == Type::Form::Named) {
        if (const auto* defining = owner(found->second->m_ModuleName)) {
            return Describe(*defining, *found->second);
        }
    }
    return {};
}
} // namespace Agni
