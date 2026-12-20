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

namespace crux {
// Non-replayable body effect (e.g. Closure) that still taints plain functions conservatively.
void record_body_effect(Program& program, SummaryEffect effect) {
    if (auto* ctx = active_body_ctx) {
        if (ctx->replaying_effects) {
            return;
        }
        ++ctx->non_replayable_effects;
        if (ctx->trace_effects) {
            ctx->active_effects.Add(effect);
        }
        return;
    }
    if (auto* summaries = program.body_summaries; summaries && summaries->replaying_effects) {
        return;
    }
    ++program.body_effects;
    if (auto* summaries = program.body_summaries; summaries && summaries->trace) {
        summaries->active_effects.Add(effect);
    }
}
// P2 b4: grows whenever a body check adds program-wide state (every registry a body may add to).
// Memos are left out: they hold the same answer whoever fills them.
uint64_t registry_effect_mark(const Program& program) {
    uint64_t mark = 0;
    mark += program.structures ? program.structures->size() : 0;
    mark += program.enumerations ? program.enumerations->size() : 0;
    mark += program.conformances.size() + program.associated_types.size() +
            program.associated_consts.size() + program.conformance_methods.size() +
            program.conformance_homes.size() + program.conformance_conditions.size() +
            program.sealed_methods.size() + program.instance_bound_checks.size() +
            program.alias_bound_checks.size() + program.deferred_copy.size() +
            program.deferred_bounds.size() + program.deferred_storage.size() +
            program.unsettled_instances.size() + program.result_shapes.size() +
            program.closure_environments.size() + program.async_polls.size() +
            program.structure_instances.size() + program.enumeration_instances.size() +
            program.tuple_structures.size() + program.const_functions.size();
    return mark;
}

EffectCaptureScope::EffectCaptureScope(const Program& p) : program_(p) {
    if (auto* active = active_body_ctx) {
        if (!active->recording_plain || active->replaying_effects) {
            return;
        }
        ctx_ = active;
        entered_ = true;
        ++ctx_->effect_scope_depth;
        return;
    }
    auto* s = p.body_summaries;
    if (!s || !s->recording_plain || s->replaying_effects) {
        return;
    }
    summaries_ = s;
    entered_ = true;
    if (s->effect_scope_depth == 0) {
        s->scope_entry_reg = registry_effect_mark(p);
    }
    ++s->effect_scope_depth;
}
// Nested operations contribute to the outer registry delta. Recording
// them again would replay the same effect twice.
std::optional<EffectRecorder> EffectCaptureScope::Recorder() const {
    if (ctx_ && !ctx_->capture_failed && ctx_->effect_scope_depth == 1) {
        return EffectRecorder(program_, ctx_->current_plain_fn, ctx_->capture_failed,
                              ctx_->result ? &ctx_->result->effects : nullptr,
                              ctx_->trace_effects ? &ctx_->active_effects : nullptr);
    }
    if (summaries_ && !summaries_->capture_failed && summaries_->effect_scope_depth == 1) {
        return EffectRecorder(program_, summaries_->current_plain_fn, summaries_->capture_failed,
                              &summaries_->pending_effects,
                              summaries_->trace ? &summaries_->active_effects : nullptr);
    }
    return std::nullopt;
}
EffectCaptureScope::~EffectCaptureScope() {
    if (!entered_) {
        return;
    }
    if (ctx_) {
        --ctx_->effect_scope_depth;
        return;
    }
    --summaries_->effect_scope_depth;
    if (summaries_->effect_scope_depth == 0) {
        summaries_->scope_reg_delta +=
            registry_effect_mark(program_) - summaries_->scope_entry_reg;
    }
}
    Checker::Checker(Program& program, Unit& unit, SemanticOptions options, const PassReport* report)
        : Checker(program, unit, options, *unit.source, nullptr) {
        if (auto* work = report ? report->m_Work.ForUnit(unit.shipped_std) : nullptr) {
            bodies_checked_ = &work->bodies_checked;
        }
    }
    Checker::Checker(Program& program, Unit& unit, SemanticOptions options, Source& source_override,
            uint64_t* bodies_checked)
        : options_(options), bodies_checked_(bodies_checked), s(source_override),
          module(unit.module), unit(unit), program(program) {}
    void Checker::init_worker_from(Checker& parent) {
        functions = parent.functions;
        scopes.ModuleScope() = parent.scopes.ModuleScope();
        cached_reexport_homes_ = parent.reexport_homes();
        cached_reexport_homes_ready_ = true;
        user_annotations_checked = parent.user_annotations_checked;
        symbols_.InitializeWorkerFrom(parent.symbols_);
    }
    bool Checker::focused_cursor() const noexcept {
        auto* index = program.resolutions;
        return index && index->probing && index->probe_focus && !program.units.empty() &&
               &unit == program.units[0].get();
    }
    const Function* Checker::canonical_current_fn(const Function* f) const noexcept {
        return (active_body_ctx && active_body_ctx->canonical_fn) ? active_body_ctx->canonical_fn
                                                                  : f;
    }
    // Runs before signatures resolve (units deps first) so array lengths can name constants
    // declared anywhere in a module or in its imports. Forward const-to-const references stay
    // unsupported. Loop 1 (register_functions) runs first, apart, so the types dump can show its
    // diagnostics (P3.4b s8 L4).
    void Checker::register_functions() {
        for (auto& f : module.functions) {
            // A parser placeholder (D227) registers poisoned: calls to it abort silently.
            if (!f.destructor_target.empty() || (f.poisoned && !f.placeholder)) {
                continue;
            }
            if (!recover_nonthrowing(s, [&] {
                    // A real function takes a placeholder's name over (D227).
                    // IS1 A6: a qualified member keys by name + qualifier.
                    const auto key = f.conformance_qualifier ? qualified_member_name(f) : f.name;
                    if (const auto found = functions.find(key);
                        found != functions.end() && !found->second->placeholder) {
                        fail_nonthrowing(s, "E0101", "duplicate function '" + key + "'", f.span);
                        return;
                    }
                    // D670: `static_assert` names the assertion in both forms (spec section 13).
                    if (f.name == "static_assert") {
                        fail_nonthrowing(s, "E0101", "'static_assert' is reserved for static assertions",
                                         f.span);
                        return;
                    }
                    functions[key] = &f;
                })) {
                f.poisoned = true;
            }
            if (aborted()) {
                break;
            }
        }
    }
    const std::vector<Checker::ConstForReq>& Checker::const_for_reqs() const {
        return fn_const_for_reqs;
    }
    const std::vector<Checker::StaticAssertReq>& Checker::static_assert_reqs() const {
        return fn_static_assert_reqs;
    }
    const std::vector<ConcreteGenericCall>& Checker::concrete_calls() const {
        return concrete_generic_calls;
    }
    const std::vector<Checker::GenericCallEdge>& Checker::generic_edges() const {
        return generic_call_edges;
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
    bool aborted() const noexcept { return aborted_ || recovery_.stopped(); }
    void propagate() { recovery_.Propagate(program); }
    Phases(Program& program, bool executable, CheckScope scope, SemanticOptions options,
           const PassReport* report)
        : program(program), report_(report), options_(options), executable(executable),
          phase_units(program, scope),
          checkers(program.units.size()) {
        program.executable_build = executable;
    }
    void prepare() { PrepareCheck(program, phase_units); }
    void declare() {
        DeclareProgram(program, phase_units, recovery_, lexical_binders, c_symbols);
    }
    // Constants first (dependencies first): field, parameter and result array lengths may name
    // them. Each unit's checker keeps its constant bindings for the body pass.
    void constants() {
        program.checking_phase = Program::phase_constants;
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            auto& unit = *program.units[index];
            checkers[index] = std::make_unique<Checker>(program, unit, options_, report_);
            checkers[index]->register_functions();
            if (checkers[index]->aborted()) {
                aborted_ = true;
                return;
            }
            checkers[index]->constants();
            if (checkers[index]->aborted()) {
                aborted_ = true;
                return;
            }
        }
    }
    // D671: const items holding a layout query, once struct fields and instances resolve.
    void layout_constants() {
        program.checking_phase = Program::phase_other;
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            if (checkers[index]) {
                checkers[index]->layout_constants();
                if (checkers[index]->aborted()) {
                    aborted_ = true;
                    return;
                }
            }
        }
    }
    // Resolve all signatures before bodies, including forward-declared value types.
    void signatures() {
        program.checking_phase = Program::phase_signatures;
        BeginSignatureBounds(program);
        ResolveTemplateBounds(program, phase_units, recovery_);
        if (aborted()) {
            return;
        }
        // RF2.d.7 (F-048): module aliases resolve after the template bounds above (dependencies
        // first, as constants did).
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            if (checkers[index]) {
                if (const auto bail = ResolveModuleAliases(program, *program.units[index]);
                    bail != SemaBailKind::kNone) {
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
            const ScopedUnitVisit visiting(program, program.units[index].get());
            auto& unit = program.units[index];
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
            const ScopedUnitVisit visiting(program, program.units[index].get());
            auto& unit = program.units[index];
            Source* operationSource = checkers[index] ? unit->source : nullptr;
            registration_.Register(*unit, operationSource);
            if (aborted()) {
                return;
            }
        }
        if (const auto bail = associated_checks_.CheckBounds(program); bail != SemaBailKind::kNone) {
            recovery_.Stop(bail);
            return;
        }
        if (const auto bail = c_symbols.CheckSignatures(); bail != SemaBailKind::kNone) {
            recovery_.Stop(bail);
            return;
        }
        {
            const Function* seen_panic_hook = nullptr;
            for (size_t index : phase_units.DeclarationOrder()) {
                auto& unit = *program.units[index];
                for (const auto& f : unit.module.functions) {
                    if (f.panic_hook) {
                        if (seen_panic_hook) {
                            (void)FailNonThrowing(
                                *unit.source, "E0810",
                                "only one @runtime::panic function is allowed per program",
                                f.span);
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
            auto& unit = *program.units[index];
            const ScopedUnitVisit visiting(program, &unit);
            if (checkers[index]) {
                if (const auto bail = BindImportedStatics(program, unit, checkers[index]->Symbols());
                    bail != SemaBailKind::kNone) {
                    recovery_.Stop(bail);
                    return;
                }
            }
        }
        if (const auto bail = ResolvePendingSignatureBounds(program); bail != SemaBailKind::kNone) {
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
        CheckTraits(program, phase_units, recovery_, options_.preview_capability_promises,
                    [&](size_t index) {
                        DistinctTypeRangeChecks range_checks;
                        if (checkers[index]) {
                            auto& checker = *checkers[index];
                            range_checks.cEnumRanges = [&](const Structure& s) {
                                checker.c_enum_ranges(s);
                            };
                            range_checks.backedEnumRanges = [&](Enumeration& e) {
                                checker.backed_enum_ranges(e);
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
        return Checker::schedule_bodies(program, phase_units, checkers, recovery_,
                                        associated_checks_, default_conformance_uses, check_scope,
                                        total_stats, report_, executable);
    }
};

void run_phases(Program& program, bool executable, CheckScope scope,
                BodyCheckRunStats* stats, const PassReport* report) {
    if (stats) {
        *stats = {};
    }
    const bool root_only = scope == CheckScope::kRootOnly;
    // Every unit keeps checking after an error (D201); its diagnostics reach the entry source
    // once, in report order, so the first is the one a stop-at-first checker would report (D202).
    auto& root = *program.units[0]->source;
    const size_t root_start = root.diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.units.size());
    for (const auto& unit : program.units) {
        starts.emplace_back(unit->source, unit->source->diagnostics.size());
    }
    program.phases_complete = false;
    CheckIndex check_scope(program);
    Phases phases(program, executable, scope, ReadSemanticOptions(program.body_summaries != nullptr),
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
                program.type_name_bytes_spent = TypeNamesSpent(program);
                if (!root_only) {
                    program.type_name_bytes_full = program.type_name_bytes_spent;
                }
            }
            program.checking_phase = Program::phase_other;
            program.root_rechecking = false;
        }
    } spent{program, false, root_only};
    bool stopped = false;
    // Wave R6e: remove catch once inner sema stops throwing
    try {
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
        const PassScope stage(progress, AnalysisPass::Check, program.units.size());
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
                return;
            }
            stopped = phases.aborted();
            if (!stopped) {
                if (const auto collected = collect_consumed_surfaces(program); !collected) {
                    std::fprintf(stderr, "internal error: %s\n", collected.error().c_str());
                    std::fflush(stderr);
                    std::abort();
                }
                program.phases_complete = true;
            }
        }
    } catch (const Stop&) {
        stopped = true;
    }
    merge_diagnostics(root, root_start, starts);
    spell_item_paths(program, root, root_start);
    if (stopped || root.diagnostics.size() > root_start) {
#if defined(__cpp_exceptions)
        // Wave R6e: remove once callers migrate to non-throwing check()
        throw Stop{};
#endif
    }
}
} // namespace
void check(Program& program, bool executable, BodyCheckRunStats* stats, const PassReport* report) {
    program.borrows_checked = false;
    run_phases(program, executable, CheckScope::kFull, stats, report);
}
void check_package_for_snapshot(Program& program, const PassReport* report) {
    program.borrows_checked = false;
    run_phases(program, false, CheckScope::kDependencySnapshot, nullptr, report);
}
void recheck_root(Program& program, bool executable, bool& needs_full, const PassReport* report) {
    needs_full = false;
    const auto reclaimed = [&] {
        if (program.reclaim_failed || program.snapshot_reclaim_failed) {
            return false;
        }
        return std::none_of(program.result_shapes.begin(), program.result_shapes.end(),
                            [](const auto& shape) { return shape->reclaim; });
    };
    const bool forgot = std::exchange(program.instances_forgotten, false);
    // Wave R6e: remove catch once run_phases and callers migrate to non-throwing
    try {
        run_phases(program, executable, CheckScope::kRootOnly, nullptr, report);
    } catch (const Stop&) {
        needs_full = forgot || !reclaimed();
        throw;
    }
    needs_full = forgot || !reclaimed();
}

auto CheckDirtyBodies(Program& program, StagedBodies& edits,
                      const std::vector<std::size_t>& orderedDirty, bool executable,
                      const PassReport* report) -> BodyCheckStatus {
    const CheckIndex check_scope(program, CheckIndex::Start::kBodies);

    reset_type_interning();
    program.executable_build = executable;
    program.checking_phase = Program::phase_bodies;
    program.type_name_budget = edits.type_name_budget;
    program.alias_result_budget = edits.alias_result_budget;
    program.type_name_bytes_prior = program.type_name_bytes_full;
    program.type_name_bytes_start = interned_type_name_bytes();
    if (!program.nominal_contains_array) {
        program.nominal_contains_array = std::make_unique<StringUnorderedMap<bool>>();
        program.nominal_contains_array->reserve(program.structures->size() +
                                                program.enumerations->size());
    }
    // Ensure every unit's constant and alias indexes are initialized.
    for (const auto& uptr : program.units) {
        auto& m = uptr->module;
        if (!m.constant_index) {
            m.constant_index = std::make_unique<StringUnorderedMap<size_t>>();
            m.constant_index->reserve(m.constants.size());
            for (size_t i = 0; i < m.constants.size(); ++i) {
                if (!m.constants[i].poisoned) {
                    (*m.constant_index)[m.constants[i].name] = i;
                }
            }
        }
        if (!m.alias_index) {
            m.alias_index = std::make_unique<StringUnorderedMap<size_t>>();
            m.alias_index->reserve(m.aliases.size());
            for (size_t i = 0; i < m.aliases.size(); ++i) {
                if (!m.aliases[i].poisoned) {
                    (*m.alias_index)[m.aliases[i].name] = i;
                }
            }
        }
    }
    struct PhaseGuard {
        Program& p;
        ~PhaseGuard() {
            p.type_name_bytes_spent = TypeNamesSpent(p);
            p.checking_phase = Program::phase_other;
            p.checking_unit = nullptr;
            p.root_rechecking = false;
        }
    } const phase_guard{program};

    std::vector<std::unique_ptr<Checker>> dirty_checkers;
    dirty_checkers.reserve(orderedDirty.size());
    const auto options = ReadSemanticOptions(program.body_summaries != nullptr);
    // Wave R6e: remove catch once inner sema stops throwing
    try {
        for (const size_t u : orderedDirty) {
            auto& unit = *program.units[u];
            auto& parsed_dirty = edits.parsed[edits.parsed_pos.at(u)];
            const ScopedUnitVisit visiting(program, &unit, ensure_arena(parsed_dirty.module).get());
            auto checker = std::make_unique<Checker>(program, unit, options, report);
            checker->prepare_for_body_recheck();
            const auto& repl = parsed_dirty.replaceable_fns;
            for (const size_t fi : repl) {
                checker->check_plain_body(unit.module.functions[fi]);
                if (checker->aborted()) {
                    return BodyCheckStatus::Stopped;
                }
            }
            dirty_checkers.push_back(std::move(checker));
        }
        for (const auto& checker : dirty_checkers) {
            checker->check_void_calls();
            if (checker->aborted()) {
                return BodyCheckStatus::Stopped;
            }
        }
        std::vector<std::span<const ConcreteGenericCall>> dirty_calls;
        dirty_calls.reserve(dirty_checkers.size());
        for (const auto& ch : dirty_checkers) {
            if (ch) {
                dirty_calls.push_back(ch->concrete_calls());
            }
        }
        if (CheckDirtyDeferredObligations(program, dirty_calls) != SemaBailKind::kNone) {
            return BodyCheckStatus::Stopped;
        }
    } catch (const Stop&) {
        return BodyCheckStatus::Stopped;
    }
    return BodyCheckStatus::Completed;
}

namespace {
const Structure* receiver_view_struct(const Program& program, const Type& type) {
    if (!program.structures || type.form != Type::Named) {
        return nullptr;
    }
    const std::string& full = type.name.str();
    if (const auto found = program.structures->find(full); found != program.structures->end()) {
        return found->second;
    }
    if (const size_t lt = full.find('<'); lt != std::string::npos) {
        if (const auto found = program.structures->find(full.substr(0, lt));
            found != program.structures->end()) {
            return found->second;
        }
    }
    return nullptr;
}
void insert_receiver_view_entry(std::vector<ReceiverViewEntry>& entries, ReceiverViewEntry entry) {
    for (const auto& existing : entries) {
        if (existing.field_indices.size() <= entry.field_indices.size() &&
            std::equal(existing.field_indices.begin(), existing.field_indices.end(),
                       entry.field_indices.begin()) &&
            (existing.exclusive || !entry.exclusive)) {
            return;
        }
    }
    std::vector<ReceiverViewEntry> kept;
    kept.reserve(entries.size() + 1);
    bool merged = false;
    for (auto& existing : entries) {
        if (existing.field_indices == entry.field_indices) {
            existing.exclusive = existing.exclusive || entry.exclusive;
            kept.push_back(std::move(existing));
            merged = true;
            continue;
        }
        if (entry.field_indices.size() < existing.field_indices.size() &&
            std::equal(entry.field_indices.begin(), entry.field_indices.end(),
                       existing.field_indices.begin()) &&
            (entry.exclusive || !existing.exclusive)) {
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
    f.exported_receiver_view = {};
    if (!f.receiver_view_written) {
        return SemaBailKind::kNone;
    }
    if (f.c_abi == Function::CAbi::Extern || !f.destructor_target.empty() || f.async_function ||
        f.closure) {
        return FailNonThrowing(source, "E0102",
                               "this function kind cannot declare a field-scoped receiver view",
                               f.receiver_view_span);
    }
    if (!f.receiver || f.parameters.empty() || !f.parameters[0].type.reference() ||
        !f.parameters[0].type.element) {
        return FailNonThrowing(
            source, "E0201",
            "a field-scoped receiver view `.{..}` requires a method with `self: &T` or "
            "`self: &mut T`",
            f.receiver_view_span);
    }
    const Structure* root_struct = receiver_view_struct(program, *f.parameters[0].type.element);
    if (!root_struct) {
        return FailNonThrowing(source, "E0102",
                               "a field-scoped receiver view `.{..}` requires a struct receiver",
                               f.receiver_view_span);
    }
    if (root_struct->c_union || root_struct->c_opaque || root_struct->c_enum ||
        root_struct->ref_struct) {
        return FailNonThrowing(source, "E0102",
                               root_struct->ref_struct
                                   ? "a field-scoped receiver view is not supported on a `ref struct`"
                                   : "cannot scope fields on a union or opaque type",
                               f.receiver_view_span);
    }
    const bool shared_self = f.parameters[0].type.form == Type::SharedReference;
    ReceiverView resolved;
    resolved.active = true;
    for (const std::string& raw : f.receiver_view_entries) {
        const size_t colon = raw.find(':');
        const bool excl = colon != std::string::npos && raw.substr(0, colon) == "mut";
        if (shared_self && excl) {
            return FailNonThrowing(
                source, "E0201",
                "cannot request exclusive field access in a shared '&T.{...}' receiver view",
                f.receiver_view_span);
        }
        const std::string path_str = colon != std::string::npos ? raw.substr(colon + 1) : raw;
        ReceiverViewEntry entry;
        entry.exclusive = excl;
        entry.span = f.receiver_view_span;
        const Structure* current = root_struct;
        size_t pos = 0;
        while (pos < path_str.size()) {
            const size_t dot = path_str.find('.', pos);
            const std::string seg =
                dot == std::string::npos ? path_str.substr(pos) : path_str.substr(pos, dot - pos);
            const bool last = dot == std::string::npos;
            size_t found_idx = SIZE_MAX;
            const Field* found_field = nullptr;
            for (size_t fi = 0; fi < current->fields.size(); ++fi) {
                if (current->fields[fi].name == seg) {
                    found_idx = fi;
                    found_field = &current->fields[fi];
                    break;
                }
            }
            if (!found_field) {
                return FailNonThrowing(source, "E0100",
                                       "type '" + current->name + "' has no field '" + seg + "'",
                                       f.receiver_view_span);
            }
            entry.field_names.push_back(seg);
            entry.field_indices.push_back(found_idx);
            if (!last) {
                const Structure* next = receiver_view_struct(program, found_field->type);
                if (!next || next->c_union || next->c_opaque) {
                    return FailNonThrowing(source, "E0102",
                                           "cannot traverse field '" + seg + "' in a receiver view",
                                           f.receiver_view_span);
                }
                current = next;
                pos = dot + 1;
            } else {
                break;
            }
        }
        insert_receiver_view_entry(resolved.entries, std::move(entry));
    }
    f.exported_receiver_view = std::move(resolved);
    return SemaBailKind::kNone;
}
} // namespace
void resolve_receiver_view(Source& source, const Program& program, Function& f) {
    if (resolve_receiver_view_nonthrowing(source, program, f) != SemaBailKind::kNone) {
#if defined(__cpp_exceptions)
        // Wave R6e: remove once partition/* and ResultBorrows migrate
        throw Stop{};
#endif
    }
}
std::string format_receiver_view(const Program& program, const Function& f,
                                 const ReceiverView& view) {
    if (!view.active) {
        return {};
    }
    const Structure* root = nullptr;
    bool mut_self = false;
    if (!f.parameters.empty()) {
        mut_self = f.parameters[0].type.form == Type::MutableReference;
        if (f.parameters[0].type.element) {
            root = receiver_view_struct(program, *f.parameters[0].type.element);
        }
    }
    std::string out = ".{";
    for (size_t i = 0; i < view.entries.size(); ++i) {
        if (i > 0) {
            out += ", ";
        }
        const auto& entry = view.entries[i];
        if (mut_self && !entry.exclusive) {
            out += '&';
        }
        if (!entry.field_names.empty()) {
            for (size_t k = 0; k < entry.field_names.size(); ++k) {
                if (k > 0) {
                    out += '.';
                }
                out += entry.field_names[k];
            }
            continue;
        }
        const Structure* cur = root;
        for (size_t k = 0; k < entry.field_indices.size(); ++k) {
            if (k > 0) {
                out += '.';
            }
            const size_t idx = entry.field_indices[k];
            if (!cur || idx >= cur->fields.size()) {
                out += '?';
                cur = nullptr;
            } else {
                out += cur->fields[idx].name;
                cur = receiver_view_struct(program, cur->fields[idx].type);
            }
        }
    }
    out += '}';
    return out;
}
std::expected<void, std::string> collect_consumed_surfaces(const Program& program) {
    return surface::CollectDependencies(program, [](const Program& checked, size_t unit) {
        return checked.body_summaries && checked.body_summaries->Skips(unit);
    });
}

std::optional<SymbolReference> resolve_type_reference(Program& program, size_t unit_index,
                                                      const std::string& name) {
    if (!program.structures || !program.enumerations || unit_index >= program.units.size()) {
        return {};
    }
    auto& unit = *program.units[unit_index];
    auto& diagnostics = unit.source->diagnostics;
    const auto preserved = diagnostics.size();
    // An editor query is not a spelled use: it must not spend the program's result budget, or
    // enough hovers would push later lookups over it.
    // A navigation lookup also reaches poisoned types (D224): poison gates checking only.
    struct BudgetRestore {
        Program& program;
        size_t spent, root_spent;
        ~BudgetRestore() {
            program.alias_result_positions = spent;
            program.root_result_positions = root_spent;
            program.navigating = false;
        }
    } restore{program, program.alias_result_positions, program.root_result_positions};
    program.navigating = true;
    // Wave R6e: remove catch once ResolveType stops throwing
    try {
        // A name that spells a type alias navigates to the alias, not through it to its target
        // (R3b.4). Only an alias checking resolved: this never resolves one (see above).
        if (const auto found = FindVisibleAlias(program, unit, name); found && found->alias.resolved) {
            return describe(found->owner, found->alias);
        }
        const auto type = ResolveType(program, unit, Type{name}, {0, 0});
        if (type.form != Type::Named) {
            return {};
        }
        auto owner = [&](const std::string& module_name) -> const Unit* {
            for (const auto& candidate : program.units) {
                if (candidate->module.name == module_name) {
                    return candidate.get();
                }
            }
            return nullptr;
        };
        if (auto found = program.structures->find(type.name); found != program.structures->end()) {
            if (const auto* defining = owner(found->second->module_name)) {
                return describe(*defining, *found->second);
            }
        }
        if (auto found = program.enumerations->find(type.name);
            found != program.enumerations->end() && found->second->type.form == Type::Named) {
            if (const auto* defining = owner(found->second->module_name)) {
                return describe(*defining, *found->second);
            }
        }
    } catch (const Stop&) {
        diagnostics.erase(diagnostics.begin() + static_cast<std::ptrdiff_t>(preserved),
                          diagnostics.end());
    } catch (const Poisoned&) {
        // An alias that failed, or never ran, before it resolved has no target to describe
        // (D201).
        return {};
    }
    return {};
}
} // namespace crux
