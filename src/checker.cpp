#include "analysis/PassReport.hpp"
#include "analysis/recheck.h"
#include "analysis/resolution.h"
#include "analysis/resolution_index.h"
#include "model/wide_decimal.h"
#include "syntax/annotations.h"
#include "arch_intrinsics.hpp"
#include "async_checks.hpp"
#include "base/depth_limits.h"
#include "base/digest.h"
#include "base/interner.h"
#include "base/origin_work.h"
#include "base/string_hash.h"
#include "sema/body/dispatch.h"
#include "sema/body/merge.h"
#include "sema/body/result.h"
#include "sema/body/task_plan.h"
#include "capability_graph.hpp"
#include "base/concurrency/worker_limits.h"
#include "const_eval.hpp"
#include "diagnostic_render.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/item_paths.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "ir/checked_shape.h"
#include "ir/type_storage.h"
#include "language/builtin_roles.h"
#include "language/capabilities.h"
#include "language/lang_items.h"
#include "ir/record_layout.h"
#include "ir/reflection.h"
#include "ir/type_shape.h"
#include "sema/gpu_layout.h"
#include "memory_ops.hpp"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/body_checks.h"
#include "model/borrow_traits.h"
#include "model/clone.h"
#include "model/declarations.h"
#include "model/deferred_checks.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/interface.h"
#include "model/link_name.h"
#include "model/module.h"
#include "model/program.h"
#include "model/qualified_member.h"
#include "model/return_move.h"
#include "model/storage_layout.h"
#include "model/store_plan.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/type_encoding.h"
#include "model/type_facts.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "owned_string.hpp"
#include "diagnostics/semantic_options.h"
#include "source/source_origin.h"
#include "sema/associated_types.h"
#include "sema/body/closure_rewrite.h"
#include "sema/body/closure_scan.h"
#include "sema/body/editor_links.h"
#include "sema/body/declaration_owner.h"
#include "sema/body/completion.h"
#include "sema/body/symbols.h"
#include "sema/body/destructure.h"
#include "sema/body/linear_use.h"
#include "sema/body/references.h"
#include "sema/body/local_types.h"
#include "sema/body/match_intervals.h"
#include "sema/body/pattern_values.h"
#include "sema/body/closure_scope.h"
#include "sema/body/function_context.h"
#include "sema/body/binding_scopes.h"
#include "sema/body/exhaustiveness.h"
#include "sema/body/closure_borrows.h"
#include "sema/body/closure_context.h"
#include "sema/body/borrowed_results.h"
#include "sema/body/AsyncOperations.hpp"
#include "sema/body/instance_request.h"
#include "sema/body/integer_folding.h"
#include "sema/body/intrinsic_methods.h"
#include "sema/body/materialize.h"
#include "sema/body/numeric_literals.h"
#include "sema/body/run_stats.h"
#include "sema/body/schedule.h"
#include "sema/body/wave_diagnostics.h"
#include "sema/body/worker_context.h"
#include "sema/body/worker_outcome.h"
#include "sema/check_program.h"
#include "sema/CheckerInternal.hpp"
#include "sema/conformance/Registration.hpp"
#include "sema/conformance/AssociatedChecks.hpp"
#include "sema/conformance/DefaultMethods.hpp"
#include "sema/conformance/Requirements.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/context.h"
#include "sema/declaration_index.h"
#include "sema/effects/capture.h"
#include "sema/effects/record.h"
#include "sema/effects/replay.h"
#include "sema/generics/owner.h"
#include "sema/generics/instance_borrows.h"
#include "sema/generics/instance_bounds.h"
#include "sema/generics/settle_instances.h"
#include "sema/generics/parameters.h"
#include "sema/generics/const_arguments.h"
#include "sema/generics/const_evaluation.h"
#include "sema/generics/bindings.h"
#include "sema/generics/StorePlan.hpp"
#include "sema/generics/bounds.h"
#include "sema/generics/self_types.h"
#include "sema/generics/callable_bounds.h"
#include "sema/generics/interface_bounds.h"
#include "sema/generics/bound_diagnostics.h"
#include "sema/generics/marker_bounds.h"
#include "sema/generics/plain_bounds.h"
#include "sema/generics/parameter_lookup.h"
#include "sema/generics/structural_bounds.h"
#include "sema/generics/type_parameters.h"
#include "sema/imported_symbols.h"
#include "sema/incremental/CheckDirtyBodies.hpp"
#include "sema/incremental/stage_bodies.h"
#include "sema/instance_types.h"
#include "sema/linear.h"
#include "sema/member_lookup.h"
#include "sema/lookup_diagnostics.h"
#include "sema/visibility.h"
#include "sema/name_lookup.h"
#include "sema/passes/c_signatures.h"
#include "sema/passes/c_symbols.h"
#include "sema/passes/annotation_declarations.h"
#include "sema/passes/body_signatures.h"
#include "sema/passes/declare.h"
#include "sema/passes/SignatureBounds.hpp"
#include "sema/passes/DistinctTypes.hpp"
#include "sema/passes/DeferredAssertions.hpp"
#include "sema/passes/TraitValidation.hpp"
#include "sema/passes/GlobalSignatures.hpp"
#include "sema/passes/FunctionSignatures.hpp"
#include "sema/passes/InterfaceSignatures.hpp"
#include "sema/passes/NominalSignatures.hpp"
#include "sema/passes/LayoutDirectives.hpp"
#include "sema/passes/TemplateSignatures.hpp"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/error_wraps.h"
#include "sema/passes/layouts.h"
#include "sema/passes/marker_declarations.h"
#include "sema/passes/prepare.h"
#include "sema/passes/signatures.h"
#include "sema/passes/units.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "sema/types/aliases.h"
#include "sema/types/simd.h"
#include "sema/types/template_resolution.h"
#include "sema/types/length_folding.h"
#include "sema/types/FrameLayout.hpp"
#include "sema/types/layout_queries.h"
#include "sema/types/language_types.h"
#include "sema/types/resolve_alias.h"
#include "sema/types/type_limits.h"
#include "sema/types/enum_backing.h"
#include "sema/types/array_storage.h"
#include "sema/types/c_representation.h"
#include "sema/types/construction.h"
#include "sema/types/facts.h"
#include "sema/types/nominal_layout.h"
#include "sema/types/resolve.h"
#include "sema/types/result_positions.h"
#include "sema/types/void_result.h"
#include "sema/surface/dependencies.h"
#include "source/package_spelling.h"
#include "source/shipped_std.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "support/stage_timer.h"
#include "model/body_summaries.h"
#include "syntax/identifier.h"
#include "syntax/parser.h"
#include "syntax/path_spans.h"
#include "syntax/selection.h"
#include "target.hpp"
#include "value_requirements.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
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
namespace {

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

}  // namespace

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
            if (!recover(s, [&] {
                    // A real function takes a placeholder's name over (D227).
                    // IS1 A6: a qualified member keys by name + qualifier.
                    const auto key = f.conformance_qualifier ? qualified_member_name(f) : f.name;
                    if (const auto found = functions.find(key);
                        found != functions.end() && !found->second->placeholder) {
                        s.fail("E0101", "duplicate function '" + key + "'", f.span);
                    }
                    // D670: `static_assert` names the assertion in both forms (spec section 13).
                    if (f.name == "static_assert") {
                        s.fail("E0101", "'static_assert' is reserved for static assertions",
                               f.span);
                    }
                    functions[key] = &f;
                })) {
                f.poisoned = true;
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
    void Checker::check_void_calls() {
        value_requirements.publish();
        for (const auto& site : void_calls) {
            recover(s, [&] {
                const auto& call = *site.call;
                for (size_t i = 0; i < call.args.size(); ++i) {
                    const auto& req = call.generic->generics[i].requires_value;
                    if (req && call.args[i].name == "void") {
                        const auto* callback = site.CallbackFor(i);
                        const VoidResultUse context(program, s, callback ? callback->use : site.use,
                                                    callback ? callback->bound : nullptr,
                                                    site.declaration);
                        VoidResultUse::Fail(program, *req->unit->source, req->span, req->kind);
                    }
                }
            });
        }
    }
    void Checker::check_bench_signature(const Function& f) {
        if (f.parameters.size() != 1 || f.parameters[0].type.form != Type::MutableReference ||
            !f.parameters[0].type.element || f.parameters[0].type.element->form != Type::Named) {
            s.fail("E0880", "a bench takes one parameter `(b: &mut std::test::Bencher)`", f.span);
        }
        if (!program.is_lang_item(LangItem::Bencher, *f.parameters[0].type.element)) {
            s.fail("E0880", "a bench parameter must have type `&mut std::test::Bencher`",
                   f.parameters[0].span);
        }
    }
    bool Checker::run_single_body_serial(Function& f, bool focused) {
        if (ClosureNeedsInference(f) || checked_closures.contains(f.name)) {
            return true; // Checked at the literal, after rewriting any captures.
        }
        if (f.builtin && !unit.shipped_std) {
            s.fail("E0801", "@runtime::builtin attaches to fn declarations in shipped std", f.span);
        }
        if (!unit.shipped_std) {
            for (const auto& a : f.annotations) {
                if (a.space == "runtime" && a.name == "print") {
                    s.fail("E0801", "@runtime::print attaches to fn declarations in shipped std",
                           a.span);
                }
            }
        }
        if (!f.target_features.empty()) {
            recover(s, [&] { target_feature_declaration(f); });
        }
        if (f.bench && !f.poisoned) {
            check_bench_signature(f);
        }
        if (f.poisoned || f.partial_body || f.c_abi == Function::CAbi::Extern || f.builtin) {
            return true; // R6a.1: an `extern C fn` (or a builtin) has no body to check
        }
        if (unit.shipped_std && f.lazy_body.end != 0) {
            return true; // L5.3 Part 2: declaration-only std body left unparsed
        }
        if (focused && !f.const_fn &&
            !(f.body && f.body->span.start <= *program.resolutions->probe_focus &&
              *program.resolutions->probe_focus <= f.body->span.end)) {
            ++program.resolutions->probe_bodies_skipped;
            return true;
        }
        auto* const summaries = program.body_summaries;
        const bool plain = summaries && SummaryPlainFunction(f);
        if (plain && f.summary_skipped) {
            return true;
        }
        const uint64_t reg_start = plain ? registry_effect_mark(program) : 0;
        const uint64_t fx_start = plain ? program.body_effects : 0;
        const auto reports = s.diagnostics.size() + s.warnings.size();
        struct PlainBodyScope {
            BodySummaries* summaries = nullptr;
            PlainBodyScope(BodySummaries* bs, bool active, const std::string& fn_link) {
                if (!active) {
                    return;
                }
                summaries = bs;
                summaries->pending_effects.clear();
                summaries->current_plain_fn = fn_link;
                summaries->capture_failed = fn_link.empty();
                summaries->effect_scope_depth = 0;
                summaries->scope_entry_reg = 0;
                summaries->scope_reg_delta = 0;
                summaries->recording_plain = true;
                if (summaries->trace) {
                    summaries->active_effects = {};
                }
            }
            ~PlainBodyScope() {
                if (summaries) {
                    summaries->recording_plain = false;
                    summaries->current_plain_fn.clear();
                }
            }
        } plain_scope(summaries, plain, f.link_name);
        const Unwind restore(*this);
        const bool checked = recover(s, [&] { body(f); });
        if (f.const_fn && checked) {
            recover(s, [&] { const_fn_subset(f); });
        }
        if (plain && summaries->current < summaries->tainted.size()) {
            const uint64_t reg_delta = registry_effect_mark(program) - reg_start;
            const uint64_t non_replayable = program.body_effects - fx_start;
            const size_t report_delta = (s.diagnostics.size() + s.warnings.size()) - reports;
            const bool untracked_registry = (reg_delta != summaries->scope_reg_delta) &&
                                            non_replayable == 0 && report_delta == 0 && checked &&
                                            !summaries->capture_failed;
            if (untracked_registry && options_.verify_summary_effects) {
                throw std::logic_error("internal error: untracked body effect in plain function '" +
                                       f.link_name + "'");
            }
            const bool committed = !untracked_registry && non_replayable == 0 &&
                                   report_delta == 0 && checked && !summaries->capture_failed &&
                                   summaries->CommitPendingEffects(summaries->current);
            if (!committed) {
                summaries->pending_effects.clear();
                summaries->tainted[summaries->current] = 1;
                if (summaries->trace) {
                    auto effects = summaries->active_effects;
                    if (report_delta != 0) {
                        effects.Add(SummaryEffect::kDiagnostic);
                    }
                    if (untracked_registry || !effects.kinds.any()) {
                        effects.Add(SummaryEffect::kRegistry);
                    }
                    summaries->observations[summaries->current].Record(f, effects);
                }
            }
        }
        return checked;
    }

    void Checker::run_serial_prefix(bool executable) {
        if (executable) {
            recover(s, [&] {
                auto it = functions.find("main");
                if (it == functions.end()) {
                    s.fail("E0107",
                           "executable requires fn main() or fn main(): <integer> (either may add "
                           "fails E)",
                           {0, 0});
                }
                auto& f = *it->second;
                if (f.poisoned) {
                    throw Poisoned{};
                }
                const bool status = f.result.form == Type::Named && f.result.integer();
                if (!f.parameters.empty() || !f.generics.empty() ||
                    (f.result.name != "void" && !status)) {
                    s.fail("E0107",
                           "main must take no parameters and return void or an integer type "
                           "(either may add fails E)",
                           f.span);
                }
            });
        }
        std::vector<Function*> const_fns;
        for (auto& f : module.functions) {
            if (f.const_fn) {
                const_fns.push_back(&f);
                if (!f.link_name.empty()) {
                    program.const_functions[f.link_name] = &f;
                }
            }
        }
        const auto target_mask_text = [](uint8_t mask) {
            static constexpr std::array<std::pair<uint8_t, std::string_view>, 5> labels = {{
                {1U << 0, "struct"},
                {1U << 1, "enum"},
                {1U << 2, "field"},
                {1U << 3, "variant"},
                {1U << 4, "fn"},
            }};
            std::string out;
            for (const auto& [bit, label] : labels) {
                if ((mask & bit) != 0) {
                    if (!out.empty()) {
                        out += ", ";
                    }
                    out += label;
                }
            }
            return out;
        };
        const bool focused = focused_cursor();
        const auto check_body = [&](Function& f) { (void)run_single_body_serial(f, focused); };
        auto has_meta_stmt_or_call = [&](const auto& self_expr, const Expr& ex) -> bool {
            if (const auto mb = meta_builtin_name(ex.text);
                mb && (*mb == "of" || *mb == "annotation" || *mb == "has_annotation")) {
                return true;
            }
            if (ex.kind == Expr::PointerMethod &&
                (ex.text == "meta_fn_annotation" || ex.text == "meta_fn_has_annotation")) {
                return true;
            }
            for (const auto& a : ex.args) {
                if (a && self_expr(self_expr, *a)) {
                    return true;
                }
            }
            for (const auto& arm : ex.arms) {
                for (const E* p : {&arm->guard, &arm->expr}) {
                    if (*p && self_expr(self_expr, **p)) {
                        return true;
                    }
                }
            }
            return false;
        };
        auto has_meta_stmt = [&](const auto& self_stmt, const Stmt& st) -> bool {
            if (st.kind == Stmt::ConstFor) {
                return true;
            }
            for (const E* p : {&st.expr, &st.condition, &st.place}) {
                if (*p && has_meta_stmt_or_call(has_meta_stmt_or_call, **p)) {
                    return true;
                }
            }
            if (st.expr) {
                for (const auto& arm : st.expr->arms) {
                    if (arm->body && self_stmt(self_stmt, *arm->body)) {
                        return true;
                    }
                }
            }
            for (const auto& child : st.statements) {
                if (child && self_stmt(self_stmt, *child)) {
                    return true;
                }
            }
            for (const S* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
                if (*child && self_stmt(self_stmt, **child)) {
                    return true;
                }
            }
            return false;
        };
        const std::vector<std::pair<Function*, Constant*>> order = const_order(const_fns);
        std::unordered_set<const Constant*> deferred_constants;
        if (!order.empty()) {
            std::unordered_set<std::string> meta_const_fns;
            for (const Function* cf : const_fns) {
                if (cf->body && has_meta_stmt(has_meta_stmt, *cf->body)) {
                    meta_const_fns.insert(cf->name);
                }
            }
            // Transitive closure over calls between const_fns.
            for (bool grew = !meta_const_fns.empty(); grew;) {
                grew = false;
                for (const Function* cf : const_fns) {
                    if (meta_const_fns.contains(cf->name) || !cf->body) {
                        continue;
                    }
                    std::vector<std::string> calls, names;
                    spelled(*cf->body, calls, names);
                    for (const std::string& callee : calls) {
                        if (meta_const_fns.contains(callee)) {
                            meta_const_fns.insert(cf->name);
                            grew = true;
                            break;
                        }
                    }
                }
            }
            std::unordered_set<std::string> deferred_names;
            for (bool grew = true; grew;) {
                grew = false;
                for (const auto& [next, constant] : order) {
                    if (!constant || deferred_constants.contains(constant)) {
                        continue;
                    }
                    bool needs_ua = has_meta_stmt_or_call(has_meta_stmt_or_call, *constant->expr);
                    if (!needs_ua) {
                        std::vector<std::string> calls, names;
                        spelled(*constant->expr, calls, names);
                        for (const auto& c : calls) {
                            if (meta_const_fns.contains(c)) {
                                needs_ua = true;
                                break;
                            }
                            if (const auto found_fn = functions.find(c);
                                found_fn != functions.end() && found_fn->second->body &&
                                has_meta_stmt(has_meta_stmt, *found_fn->second->body)) {
                                needs_ua = true;
                                break;
                            }
                            if (const auto sel = FindModuleMember(program, unit, c)) {
                                for (const auto& rf : sel->first->functions) {
                                    if (rf.name == sel->second && rf.body &&
                                        has_meta_stmt(has_meta_stmt, *rf.body)) {
                                        needs_ua = true;
                                        break;
                                    }
                                }
                            }
                            if (needs_ua) {
                                break;
                            }
                        }
                        for (const auto& n : names) {
                            if (deferred_names.contains(n.substr(0, n.find('.')))) {
                                needs_ua = true;
                                break;
                            }
                        }
                    }
                    if (needs_ua) {
                        deferred_constants.insert(constant);
                        deferred_names.insert(constant->name);
                        grew = true;
                    }
                }
            }
            for (const auto& [next, constant] : order) {
                if (next) {
                    check_body(*next);
                } else if (!deferred_constants.contains(constant)) {
                    const Unwind restore(*this);
                    check_constant(*constant);
                }
            }
        }
        check_user_annotations(target_mask_text);
        user_annotations_checked = true;
        // UA: instances made before this point copied the unchecked lists: copy them again.
        bool any_struct_ua = false;
        for (const auto& st : module.structures) {
            if (!st.generics.empty() && !st.user_annotations.empty()) {
                any_struct_ua = true;
                break;
            }
            if (!st.generics.empty()) {
                for (const auto& fl : st.fields) {
                    if (!fl.user_annotations.empty()) {
                        any_struct_ua = true;
                        break;
                    }
                }
                if (any_struct_ua) {
                    break;
                }
            }
        }
        if (any_struct_ua) {
            for (auto& instance : program.structure_instances) {
                if (instance->instance_of && instance->instance_of->module_name == module.name) {
                    CopyInstanceAnnotations(*instance, *instance->instance_of);
                }
            }
        }
        bool any_enum_ua = false;
        for (const auto& en : module.enumerations) {
            if (!en.generics.empty() && !en.user_annotations.empty()) {
                any_enum_ua = true;
                break;
            }
            if (!en.generics.empty()) {
                for (const auto& v : en.variants) {
                    if (!v.user_annotations.empty()) {
                        any_enum_ua = true;
                        break;
                    }
                    for (const auto& fl : v.fields) {
                        if (!fl.user_annotations.empty()) {
                            any_enum_ua = true;
                            break;
                        }
                    }
                    if (any_enum_ua) {
                        break;
                    }
                }
                if (any_enum_ua) {
                    break;
                }
            }
        }
        if (any_enum_ua) {
            for (auto& instance : program.enumeration_instances) {
                if (instance->instance_of && instance->instance_of->module_name == module.name) {
                    CopyInstanceAnnotations(*instance, *instance->instance_of);
                }
            }
        }
        // Fold concrete meta annotation queries that appeared in const_fn bodies before
        // check_user_annotations ran so runtime calls to non-generic const fns work cleanly.
        auto resolve_deferred_expr = [&](const auto& self_ex, E& ex) -> void {
            if (!ex) {
                return;
            }
            for (auto& a : ex->args) {
                self_ex(self_ex, a);
            }
            for (auto& arm : ex->arms) {
                self_ex(self_ex, arm->guard);
                self_ex(self_ex, arm->expr);
            }
            if (ex->kind == Expr::PointerMethod &&
                (ex->text == "meta_fn_annotation" || ex->text == "meta_fn_has_annotation") &&
                !TypeMentionsParameter(ex->cast_type)) {
                for (const auto& u : program.units) {
                    for (const auto& fn_item : u->module.functions) {
                        if (fn_item.link_name == ex->link_name) {
                            const Type ann_copy = ex->cast_type;
                            fold_meta_fn_query(ex, ex->text == "meta_fn_has_annotation", fn_item,
                                               ann_copy);
                            return;
                        }
                    }
                }
            }
            if (ex->kind == Expr::Call && ex->instance_call && ex->instance_call->generic &&
                ex->instance_call->generic->builtin) {
                if (program.builtin_family(*ex->instance_call->generic) == BuiltinFamily::Meta &&
                    (ex->instance_call->generic->name == "Type.annotation" ||
                     ex->instance_call->generic->name == "Type.has") &&
                    !ex->args.empty() && ex->instance_call->args.size() >= 2) {
                    const auto recv = program.structures->find(ex->args[0]->type.name.str());
                    if (recv != program.structures->end() && !recv->second->instance_args.empty()) {
                        const Type target = recv->second->instance_args[0];
                        const Type ann = ex->instance_call->args[1];
                        if (!TypeMentionsParameter(target) && !TypeMentionsParameter(ann)) {
                            fold_meta_type_query(ex, ex->instance_call->generic->name, target,
                                                 &ann);
                        }
                    }
                }
            }
        };
        auto resolve_deferred_stmt = [&](const auto& self_st, Stmt& st) -> void {
            for (E* p : {&st.expr, &st.condition, &st.place}) {
                if (*p) {
                    resolve_deferred_expr(resolve_deferred_expr, *p);
                }
            }
            if (st.expr) {
                for (auto& arm : st.expr->arms) {
                    if (arm->body) {
                        self_st(self_st, *arm->body);
                    }
                }
            }
            for (auto& child : st.statements) {
                if (child) {
                    self_st(self_st, *child);
                }
            }
            for (S* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
                if (*child) {
                    self_st(self_st, **child);
                }
            }
        };
        for (Function* cf : const_fns) {
            if (cf->body) {
                resolve_deferred_stmt(resolve_deferred_stmt, *cf->body);
            }
        }
        for (const auto& [next, constant] : order) {
            if (!next && deferred_constants.contains(constant)) {
                const Unwind restore(*this);
                check_constant(*constant);
            }
        }
        for (auto& g : module.globals) {
            if (g.is_static && !g.poisoned && !recover(s, [&] {
                    const Unwind restore(*this);
                    static_value(g);
                })) {
                g.poisoned = true;
            }
        }
        (void)reexport_homes();
    }

    void Checker::run_post_bodies(bool focused) {
        for (auto& f : module.functions) {
            if (!f.const_fn && f.closure) {
                (void)run_single_body_serial(f, focused);
            }
        }
        if (!focused) {
            for (auto& assertion : module.static_asserts) {
                const Unwind restore(*this);
                recover(s, [&] { static_assertion(assertion.expr, true); });
            }
        }
    }

    void Checker::run(bool executable) {
        run_serial_prefix(executable);
        const bool focused = focused_cursor();
        for (auto& f : module.functions) {
            if (!f.const_fn && !f.closure) {
                (void)run_single_body_serial(f, focused);
            }
        }
        for (auto& fp : module.synthesized_methods) {
            if (fp->default_body_template && !fp->const_fn) {
                (void)run_single_body_serial(*fp, focused);
            }
        }
        run_post_bodies(focused);
    }

    WorkerOutcome Checker::run_speculative_worker(Checker& parent, Function& orig,
                                                bool is_synthesized, BodyResult& br) {
        WorkerOutcome out;
        if (orig.const_fn || orig.closure || (is_synthesized && !orig.default_body_template)) {
            out.skipped = true;
            return out;
        }
        if (orig.poisoned || orig.partial_body || orig.c_abi == Function::CAbi::Extern ||
            (orig.builtin && parent.unit.shipped_std) ||
            (parent.unit.shipped_std && orig.lazy_body.end != 0) || orig.summary_skipped) {
            out.skipped = true;
            return out;
        }

        Source worker_source;
        worker_source.path = parent.s.path;
        worker_source.text = parent.s.text;
        worker_source.line_starts = parent.s.line_starts;
        worker_source.indexed_size = parent.s.indexed_size;

        // A speculative attempt publishes its local count only with its accepted result.
        uint64_t bodies_checked = 0;
        Checker worker(parent.program, parent.unit, parent.options_, worker_source, &bodies_checked);
        worker.init_worker_from(parent);

        auto draft = CloneFunctionForBody(orig);
        auto* const summaries = parent.program.body_summaries;
        const bool plain = summaries && SummaryPlainFunction(orig);
        out.plain = plain;

        BodyCheckContext ctx;
        ctx.program = &parent.program;
        ctx.unit = &parent.unit;
        ctx.task_source = &worker_source;
        ctx.result = &br;
        ctx.canonical_fn = &orig;
        ctx.draft_fn = draft.get();
        ctx.speculative = true;
        ctx.checking_unit = &parent.unit;
        ctx.base_alias_result_positions = parent.program.alias_result_positions;
        if (plain) {
            ctx.recording_plain = true;
            ctx.current_plain_fn = orig.link_name;
            ctx.capture_failed = orig.link_name.empty();
            ctx.trace_effects = summaries->trace;
        }

        const ScopedWorkerContext ctx_guard(ctx);

        try {
            if (orig.builtin && !parent.unit.shipped_std) {
                worker_source.fail("E0801",
                                   "@runtime::builtin attaches to fn declarations in shipped std",
                                   orig.span);
            }
            if (!parent.unit.shipped_std) {
                for (const auto& a : orig.annotations) {
                    if (a.space == "runtime" && a.name == "print") {
                        worker_source.fail(
                            "E0801", "@runtime::print attaches to fn declarations in shipped std",
                            a.span);
                    }
                }
            }
            if (!orig.target_features.empty()) {
                recover(worker_source, [&] { worker.target_feature_declaration(orig); });
            }
            if (orig.bench && !orig.poisoned) {
                worker.check_bench_signature(orig);
            }
            const Unwind restore(worker);
            out.checked = recover(worker_source, [&] { worker.body(*draft); });
        } catch (const DeferBodyTask&) {
            br.diagnostics.clear();
            br.warnings.clear();
            br.effects.clear();
            br.instance_requests.clear();
            out.deferred = true;
            out.defer_non_instance = ctx.defer_non_instance;
            out.miss_request = std::move(ctx.miss_request);
            if (out.miss_request) {
                br.RecordInstance(*out.miss_request);
            }
            return out;
        } catch (const Stop&) {
            out.stopped = true;
        }

        br.telemetry.bodies_checked = bodies_checked;

        out.capture_failed = ctx.capture_failed;
        out.non_replayable_effects = ctx.non_replayable_effects;
        out.active_effects = ctx.active_effects;
        out.touched_non_root_structs = std::move(ctx.touched_non_root_structs);
        out.touched_non_root_enums = std::move(ctx.touched_non_root_enums);
        out.implicit_import_uses = std::move(ctx.implicit_import_uses);
        out.delta_alias_result_positions = ctx.delta_alias_result_positions;
        out.delta_root_result_positions = ctx.delta_root_result_positions;
        out.delta_std_result_positions = ctx.delta_std_result_positions;
        out.has_const_for = ctx.has_const_for;
        out.reclaim_failed = ctx.reclaim_failed;
        out.snapshot_reclaim_failed = ctx.snapshot_reclaim_failed;

        for (auto& r : worker.fn_const_for_reqs) {
            if (r.fn == draft.get()) {
                r.fn = &orig;
            }
        }
        for (auto& r : worker.fn_static_assert_reqs) {
            if (r.fn == draft.get()) {
                r.fn = &orig;
            }
        }
        for (auto& e : worker.generic_call_edges) {
            if (e.caller == draft.get()) {
                e.caller = &orig;
            }
        }
        for (auto& h : worker.default_self_equated_hits) {
            if (h.first == draft.get()) {
                h.first = &orig;
            }
        }

        out.const_for_reqs = std::move(worker.fn_const_for_reqs);
        out.static_assert_reqs = std::move(worker.fn_static_assert_reqs);
        out.concrete_calls = std::move(worker.concrete_generic_calls);
        out.generic_edges = std::move(worker.generic_call_edges);
        out.void_calls_out = std::move(worker.void_calls);
        out.self_hits = std::move(worker.default_self_equated_hits);
        out.draft = std::move(draft);

        out.diag_count = worker_source.diagnostics.size();
        out.warn_count = worker_source.warnings.size();
        for (auto& d : worker_source.diagnostics) {
            br.RecordDiagnostic(std::move(d));
        }
        for (auto& w : worker_source.warnings) {
            br.RecordWarning(std::move(w));
        }
        return out;
    }

    void Checker::commit_worker_outcome(Function& orig, WorkerOutcome& out, BodyResult& br,
                               bool commit_summary) {
        if (out.draft) {
            CommitFunctionDraft(orig, *out.draft, br.key.base_symbol, br.next_local_symbol, symbols_.SerialCursor());
        }
        if (bodies_checked_) {
            *bodies_checked_ += br.telemetry.bodies_checked;
        }
        ApplyWorkerState(program, unit, out);
        for (const Module* home : out.implicit_import_uses) {
            note_import_use(home);
        }
        for (auto& r : out.const_for_reqs) {
            fn_const_for_reqs.push_back(std::move(r));
        }
        for (auto& r : out.static_assert_reqs) {
            fn_static_assert_reqs.push_back(std::move(r));
        }
        for (auto& c : out.concrete_calls) {
            concrete_generic_calls.push_back(std::move(c));
        }
        const size_t first_edge = generic_call_edges.size();
        for (auto& e : out.generic_edges) {
            generic_call_edges.push_back(std::move(e));
        }
        if (!orig.generics.empty() && !program.navigating) {
            value_requirements.record(program, unit, orig,
                                      std::span(generic_call_edges).subspan(first_edge));
        }
        for (auto& v : out.void_calls_out) {
            void_calls.push_back(std::move(v));
        }
        for (auto& h : out.self_hits) {
            default_self_equated_hits.push_back(std::move(h));
        }
        if (commit_summary && out.plain && program.body_summaries) {
            auto* summaries = program.body_summaries;
            if (summaries->current < summaries->tainted.size()) {
                const size_t report_delta = out.diag_count + out.warn_count;
                const bool committed =
                    out.non_replayable_effects == 0 && report_delta == 0 && out.checked &&
                    !out.capture_failed && !out.stopped && [&] {
                        summaries->pending_effects = std::move(br.effects);
                        return summaries->CommitPendingEffects(summaries->current);
                    }();
                if (!committed) {
                    summaries->pending_effects.clear();
                    summaries->tainted[summaries->current] = 1;
                    if (summaries->trace) {
                        auto effects = out.active_effects;
                        if (report_delta != 0) {
                            effects.Add(SummaryEffect::kDiagnostic);
                        }
                        if (!effects.kinds.any()) {
                            effects.Add(SummaryEffect::kRegistry);
                        }
                        summaries->observations[summaries->current].Record(orig, effects);
                    }
                }
            }
            program.body_effects += out.non_replayable_effects;
        }
    }
    void Checker::annotation_value_text(const const_eval::Value& v, const Type& type,
                                      const Program& program, std::ostringstream& out) {
        if (type.form == Type::Named) {
            if (type.name == "bool") {
                out << (v.bits != 0 ? "b1" : "b0");
                return;
            }
            if (type.character()) {
                out << 'c' << static_cast<uint32_t>(v.bits);
                return;
            }
            if (type.integer()) {
                out << 'i' << type.name << ':' << WideDecimal(v.bits);
                return;
            }
            if (type.floating()) {
                out << 'f' << type.name << ':' << floating_bits(const_eval::float_value(v.bits));
                return;
            }
            if (type.string_view()) {
                const std::string& sv = v.text ? *v.text : std::string();
                out << 't' << sv.size() << ':' << sv;
                return;
            }
            if (program.enumerations->contains(type.name)) {
                out << 'e' << type.name << ':' << WideDecimal(v.bits);
                return;
            }
            if (const auto st = program.structures->find(type.name);
                st != program.structures->end()) {
                const Structure& structure = *st->second;
                out << 's' << type.name << '{';
                for (size_t i = 0; i < structure.fields.size() && i < v.parts.size(); ++i) {
                    if (i > 0) {
                        out << ',';
                    }
                    out << structure.fields[i].name << '=';
                    annotation_value_text(v.parts[i], structure.fields[i].type, program, out);
                }
                out << '}';
                return;
            }
        }
        if (type.form == Type::Array && type.element) {
            out << 'a' << type.length << '[';
            for (size_t i = 0; i < v.parts.size(); ++i) {
                if (i > 0) {
                    out << ',';
                }
                annotation_value_text(v.parts[i], *type.element, program, out);
            }
            out << ']';
        }
    }
    void Checker::annotation_display_text(const const_eval::Value& v, const Type& type,
                                        const Program& program, std::ostringstream& out) {
        if (type.form == Type::Named) {
            if (type.name == "bool") {
                out << (v.bits != 0 ? "true" : "false");
                return;
            }
            if (type.character()) {
                const uint32_t ch = static_cast<uint32_t>(v.bits);
                if (ch >= 0x20 && ch < 0x7f && ch != '\'' && ch != '\\') {
                    out << '\'' << static_cast<char>(ch) << '\'';
                } else {
                    out << "'\\u{" << std::hex << ch << std::dec << "}'";
                }
                return;
            }
            if (type.integer()) {
                out << WideDecimal(v.bits);
                return;
            }
            if (type.floating()) {
                out << const_eval::float_value(v.bits);
                return;
            }
            if (type.string_view()) {
                out << '"';
                if (v.text) {
                    for (const char ch : *v.text) {
                        const auto c = static_cast<unsigned char>(ch);
                        if (c == '"') {
                            out << "\\\"";
                        } else if (c == '\\') {
                            out << "\\\\";
                        } else if (c == '\n') {
                            out << "\\n";
                        } else if (c == '\r') {
                            out << "\\r";
                        } else if (c == '\t') {
                            out << "\\t";
                        } else {
                            out << ch;
                        }
                    }
                }
                out << '"';
                return;
            }
            if (const auto en = program.enumerations->find(type.name);
                en != program.enumerations->end()) {
                out << crux::display_type(type);
                const auto& variants = en->second->variants;
                if (v.bits >= 0 && v.bits < static_cast<Wide>(variants.size())) {
                    out << '.' << variants[static_cast<size_t>(v.bits)].name;
                }
                return;
            }
            if (const auto st = program.structures->find(type.name);
                st != program.structures->end()) {
                const Structure& structure = *st->second;
                out << crux::display_type(type) << " {";
                for (size_t i = 0; i < structure.fields.size() && i < v.parts.size(); ++i) {
                    out << (i == 0 ? " " : ", ") << structure.fields[i].name << ": ";
                    annotation_display_text(v.parts[i], structure.fields[i].type, program, out);
                }
                out << (v.parts.empty() ? "}" : " }");
                return;
            }
        }
        if (type.form == Type::Array && type.element) {
            out << '[';
            for (size_t i = 0; i < v.parts.size(); ++i) {
                if (i > 0) {
                    out << ", ";
                }
                annotation_display_text(v.parts[i], *type.element, program, out);
            }
            out << ']';
        }
    }
    void Checker::body(Function& f) {
        const DeprecatedSuppressGuard dep_guard(FindDeprecation(f.annotations).has_value());
        const void* owner_decl = nullptr;
        if (f.method_type && f.method_type->form == Type::Named) {
            if (auto st = program.structures->find(f.method_type->name);
                st != program.structures->end()) {
                owner_decl = st->second->instance_of ? st->second->instance_of : st->second;
            } else if (auto en = program.enumerations->find(f.method_type->name);
                       en != program.enumerations->end()) {
                owner_decl = en->second->instance_of ? en->second->instance_of : en->second;
            }
        }
        const DeprecatedOwnerGuard owner_guard(owner_decl);
        // R4d d3: a capturing closure's body checks only after its literal rewrote it (the
        // enclosing body runs first); a literal that never checked has reported its error.
        if (f.closure && !f.closure_rewritten) {
            if (!f.closure_scanned) {
                std::vector<std::string> rebound;
                f.closure_scanned = true;
                ScanClosure(f, rebound, [&](const std::string& inner) {
                    return capturing_closure(inner, f.span);
                });
            }
            if (!f.closure_captures.empty()) {
                return;
            }
        }
        // D115: a generic body checks once, here, with its parameters opaque.
        if (bodies_checked_) {
            ++*bodies_checked_;
        }
        const TypeParameters generic_scope(program, f);
        scope_floor = scopes.Size();
        scopes.Push();
        result = f.result;
        current_function = &f;
        struct SelfEqGuard {
            std::unordered_set<std::string>& set;
            std::unordered_set<std::string> prev;
            SelfEqGuard(std::unordered_set<std::string>& s, std::unordered_set<std::string> next)
                : set(s), prev(std::move(s)) {
                set = std::move(next);
            }
            ~SelfEqGuard() {
                set = std::move(prev);
            }
        } self_eq_guard(default_self_eq_params,
                        canonical_current_fn(&f)->default_body_template
                            ? default_interface_self_params(unit, *canonical_current_fn(&f))
                            : std::unordered_set<std::string>{});
        if (f.async_function && !f.async_op &&
            !(f.closure && (f.infer_closure_result ||
                            (f.result.form == Type::Named && f.result.name.empty())))) {
            async_signature(f);
        }
        // An unsafe fn body is not an unsafe block (D556); the caller's depth comes back after.
        const DepthRestore depth(unsafe_depth, 0);
        for (auto& p : f.parameters) {
            p.symbol = symbols_.Bind(p.name, p.type, p.mutable_binding, p.span);
        }
        const auto first_edge = generic_call_edges.size();
        bool returns = statement(*f.body, false);
        if (f.async_function && f.closure && !f.async_op) {
            if (f.result.form == Type::Named && f.result.name.empty()) {
                f.result = canonical_type("void");
            }
            async_signature(f);
        }
        current_function = nullptr;
        if (!f.generics.empty() && !program.navigating && !active_body_ctx) {
            value_requirements.record(program, unit, f,
                                      std::span(generic_call_edges).subspan(first_edge));
        }
        if (f.never_result && !returns) {
            s.fail("E0815",
                   "a `never` function can reach the end of its body; end every path in a call to "
                   "a `never` function or a literal while (true) without break",
                   f.span);
        }
        if (f.result.name != "void" && !returns) {
            s.fail("E0108",
                   "non-void function must return on every path (only a literal while "
                   "(true) without break never completes)",
                   f.span);
        }
        scopes.Pop();
    }
    // Phase 7A: Prepare a fresh Checker on an already-checked unit whose declarations, constants,
    // globals, and annotations are unchanged, so only its plain function bodies need rechecking.
    void Checker::prepare_for_body_recheck() {
        register_functions();
        auto& scope = scopes.ModuleScope();
        for (const auto& c : module.constants) {
            if (c.symbol >= 0 && c.symbol >= symbols_.NextId()) {
                symbols_.SerialCursor() = c.symbol + 1;
            }
            if (c.poisoned) {
                scope[c.name] = {c.type, -1, false, {}, {}, c.link_name, true};
                continue;
            }
            if (c.symbol >= 0) {
                symbols_.RecordConstant(c);
            }
            Binding b;
            b.type = c.type;
            b.id = c.symbol;
            b.mut = false;
            b.link_name = c.link_name;
            if (c.expr && static_view_literal(c)) {
                b.view = &c;
            } else if (c.expr && composite_constant(c)) {
                b.composite = &c;
            } else if (c.expr) {
                b.constant = c.expr->constant;
                b.floating_constant = c.expr->floating_constant;
            }
            scope[c.name] = std::move(b);
        }
        for (const auto& g : module.globals) {
            if (g.poisoned) {
                continue;
            }
            if (g.c_extern) {
                recover(s, [&] { symbols_.BindForeign(g); });
            } else if (g.is_static) {
                recover(s, [&] { symbols_.BindStatic(g, g.name, g.span); });
            }
        }
        for (const auto& [name, symbol] : unit.imported_symbols) {
            if (symbol.kind != Unit::ImportedSymbol::Static) {
                continue;
            }
            for (const auto& g : program.units[symbol.unit]->module.globals) {
                if (g.is_static && g.name == symbol.name && !g.poisoned) {
                    recover(s, [&] { symbols_.BindStatic(g, name, symbol.import_span); });
                }
            }
        }
        user_annotations_checked = true;
    }

    void Checker::check_plain_body(Function& f) {
        if (f.builtin && !unit.shipped_std) {
            s.fail("E0801", "@runtime::builtin attaches to fn declarations in shipped std", f.span);
        }
        if (!unit.shipped_std) {
            for (const auto& a : f.annotations) {
                if (a.space == "runtime" && a.name == "print") {
                    s.fail("E0801", "@runtime::print attaches to fn declarations in shipped std",
                           a.span);
                }
            }
        }
        if (!f.target_features.empty()) {
            recover(s, [&] { target_feature_declaration(f); });
        }
        if (f.bench && !f.poisoned) {
            check_bench_signature(f);
        }
        if (f.poisoned || f.partial_body || f.c_abi == Function::CAbi::Extern || f.builtin) {
            return;
        }
        if (unit.shipped_std && f.lazy_body.end != 0) {
            return; // L5.3 Part 2: declaration-only std body left unparsed
        }
        const Unwind restore(*this);
        recover(s, [&] { body(f); });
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
  public:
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
            checkers[index]->constants();
        }
    }
    // D671: const items holding a layout query, once struct fields and instances resolve.
    void layout_constants() {
        program.checking_phase = Program::phase_other;
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            if (checkers[index]) {
                checkers[index]->layout_constants();
            }
        }
    }
    // Resolve all signatures before bodies, including forward-declared value types.
    void signatures() {
        program.checking_phase = Program::phase_signatures;
        BeginSignatureBounds(program);
        ResolveTemplateBounds(program, phase_units, recovery_);
        // RF2.d.7 (F-048): module aliases resolve after the template bounds above (dependencies
        // first, as constants did).
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            if (checkers[index]) {
                ResolveModuleAliases(program, *program.units[index]);
            }
        }
        ResolveLayoutDirectives(program, phase_units, recovery_);
        ResolveNominalSignatures(program, phase_units, recovery_);
        ResolveInterfaceSignatures(program, phase_units, recovery_, requirements_);
        for (size_t index : phase_units.DeclarationOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            auto& unit = program.units[index];
            ResolveFunctionSignatures(program, *unit, recovery_, lexical_binders, checkers[index] != nullptr);
            if (checkers[index]) {
                ResolveGlobalSignatures(program, *unit, index, recovery_, c_symbols, checkers[index]->Symbols());
            }
        }
        // Conformances (including default-body method synthesis) run after every unit's
        // function and default-body template signatures are resolved.
        for (size_t index : phase_units.DeclarationOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            auto& unit = program.units[index];
            Source* operationSource = checkers[index] ? unit->source : nullptr;
            registration_.Register(*unit, operationSource);
        }
        associated_checks_.CheckBounds(program);
        c_symbols.CheckSignatures();
        {
            const Function* seen_panic_hook = nullptr;
            for (size_t index : phase_units.DeclarationOrder()) {
                auto& unit = *program.units[index];
                for (const auto& f : unit.module.functions) {
                    if (f.panic_hook) {
                        if (seen_panic_hook) {
                            unit.source->fail("E0810",
                                              "only one @runtime::panic function is allowed per "
                                              "program",
                                              f.span);
                        } else {
                            seen_panic_hook = &f;
                        }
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
                BindImportedStatics(program, unit, checkers[index]->Symbols());
            }
        }
        ResolvePendingSignatureBounds(program);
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
    // Run once under the unit and progress scopes. Parallel prefixes also
    // retain their diagnostics until commit in dependency order.
    void PrepareUnitBodies(Unit& unit, size_t index) {
        CheckBodySignatures(program, unit, recovery_);
        if (program.body_summaries) {
            program.body_summaries->EnterUnit(program, index, ParseLazyBody); // P2 b4
        }
    }
    void bodies(CheckIndex& check_scope, BodyCheckRunStats& total_stats) {
        program.checking_phase = Program::phase_bodies;
        check_scope.PrepareBodies();
        program.nominal_contains_array = std::make_unique<StringUnorderedMap<bool>>();
        if (program.structures && program.enumerations) {
            program.nominal_contains_array->reserve(program.structures->size() +
                                                    program.enumerations->size());
        }
        associated_checks_.CheckMarkers(program);
        struct ReplaySession {
            Program& owner_;
            BodySummaries* summaries;
            std::vector<std::unique_ptr<Checker>>& checkers;
            std::optional<EffectReplay> replay;

            ReplaySession(Program& owner, std::vector<std::unique_ptr<Checker>>& ch)
                : owner_(owner), summaries(owner.body_summaries), checkers(ch) {}
            ReplaySession(const ReplaySession&) = delete;
            ReplaySession& operator=(const ReplaySession&) = delete;
            ~ReplaySession() {
                if (summaries) {
                    summaries->replay_effect = nullptr;
                }
            }

            bool Apply(const RecordedEffect& fx) {
                const size_t unit_idx = summaries->current;
                try {
                    auto action = replay->Apply(fx, unit_idx);
                    if (auto* call = std::get_if<ReplayGenericCall>(&action)) {
                        if (unit_idx < checkers.size() && checkers[unit_idx]) {
                            checkers[unit_idx]->replay_concrete_generic_call(
                                call->callee, std::move(call->args), call->use, call->callee->span);
                        }
                        return true;
                    }
                    if (auto* op = std::get_if<ReplayAsyncOperation>(&action)) {
                        if (op->owner >= checkers.size() || !checkers[op->owner]) {
                            return false;
                        }
                        auto& owner = *owner_.units[op->owner];
                        EnsureAsyncOperation(owner_, owner, *owner.source, *op->target);
                        return true;
                    }
                    return std::get<bool>(action);
                } catch (...) {
                    return false;
                }
            }
        } session(program, checkers);
        if (auto* summaries = program.body_summaries) {
            session.replay.emplace(program, summaries->replayed_instance_calls,
                                   summaries->replayed_fn_instance_calls);
            summaries->replay_effect = [&session](const RecordedEffect& fx) {
                return session.Apply(fx);
            };
        }
        const auto& order = phase_units.DependencyOrder();
        const auto* progress = report_ ? report_->m_Progress : nullptr;
        if (progress) {
            progress->Reset(order.size());
        }
        bool any_focused = false;
        for (size_t index : order) {
            if (checkers[index] && checkers[index]->focused_cursor()) {
                any_focused = true;
                break;
            }
        }
        const bool eligible = !program.navigating && !any_focused && !program.resolutions &&
                              !thread_scopes_bound();
        const auto body_policy = eligible ? ReadBodyWorkerPolicy() : BodyWorkerPolicy{false, 0};
        const bool allow_parallel = body_policy.Workers(order.size() * 8 + 16) > 1;
        std::vector<BodyTaskKey> planned_tasks;
        size_t planned_workers = 1;
        if (allow_parallel) {
            planned_tasks = PlanBodyTasks(program, order, 1, 1 << 16, true);
            planned_workers = body_policy.Workers(planned_tasks.size());
        }
        if (planned_workers <= 1) {
            for (size_t index : order) {
                const ScopedUnitVisit visiting(program, program.units[index].get());
                auto& unit = *program.units[index];
                const PassStep step(progress, unit.module.name);
                PrepareUnitBodies(unit, index);
                checkers[index]->run(executable && index == 0);
                // The next unit's summary key reads its imports' interfaces.
                checkers[index]->check_void_calls();
                CheckResultLayouts(program, unit, ActiveWorkerLayouts());
            }
        } else {
            std::vector<UnitPrefixCapture> prefix_captures(program.units.size());
            const auto batches = PlanBodyBatches(program, order);

            int32_t initial_base_symbol = 1 << 16;
            for (const auto& batch : batches) {
                if (batch.empty()) {
                    continue;
                }
                bool any_prefix_stopped = false;
                for (size_t index : batch) {
                    const ScopedUnitVisit visiting(program, program.units[index].get());
                    auto& unit = *program.units[index];
                    const PassStep step(progress, unit.module.name);
                    const size_t diag_start = unit.source->diagnostics.size();
                    const size_t warn_start = unit.source->warnings.size();
                    try {
                        PrepareUnitBodies(unit, index);
                        checkers[index]->run_serial_prefix(executable && index == 0);
                        prefix_captures[index].entered = true;
                        initial_base_symbol =
                            std::max(initial_base_symbol, checkers[index]->Symbols().NextId() + 1);
                    } catch (const Stop&) {
                        prefix_captures[index].stopped = true;
                        any_prefix_stopped = true;
                    }
                    prefix_captures[index].Detach(*unit.source, diag_start, warn_start);
                    if (any_prefix_stopped) {
                        break;
                    }
                }

                std::vector<size_t> active_units;
                active_units.reserve(batch.size());
                for (size_t index : batch) {
                    if (prefix_captures[index].entered && !prefix_captures[index].stopped) {
                        active_units.push_back(index);
                    }
                }
                std::vector<BodyTaskKey> keys =
                    PlanBodyTasks(program, active_units, initial_base_symbol, 1 << 16, true);
                std::vector<WorkerOutcome> outcomes(keys.size());
                std::vector<BodyResult> committed_results(keys.size());

                auto slot_of = [&](const BodyTaskKey& key) -> size_t {
                    const auto it = std::lower_bound(keys.begin(), keys.end(), key);
                    return static_cast<size_t>(it - keys.begin());
                };
                auto fn_for_key = [&](const BodyTaskKey& key) -> Function& {
                    auto& u = *program.units[key.unit_index];
                    return key.is_synthesized ? *u.module.synthesized_methods[key.decl_index]
                                              : u.module.functions[key.decl_index];
                };

                auto run_wave = [&](const std::vector<BodyTaskKey>& wave_keys,
                                    BodyCheckRunStats& stats_accum) {
                    if (wave_keys.empty()) {
                        return;
                    }
                    WaveDiagnostics diagnostics(program);
                    std::vector<BodyResult> wave_results;
                    const BodyMergeStats mstats = RunParallelBodyChecks(
                        program, wave_keys, body_policy,
                        [&](BodyResult& br) {
                            const size_t slot = slot_of(br.key);
                            Function& orig = fn_for_key(br.key);
                            outcomes[slot] = Checker::run_speculative_worker(
                                *checkers[br.key.unit_index], orig, br.key.is_synthesized, br);
                        },
                        &wave_results);
                    stats_accum.unique_instances += mstats.unique_instances_committed;
                    stats_accum.deduped_instances += mstats.duplicate_instances_deduped;

                    // Detach diagnostics/warnings merged by RunParallelBodyChecks per slot so
                    // Step 3 adopts diagnostics in exact topological `order` + `decl_index`.
                    for (size_t wi = 0; wi < wave_results.size(); ++wi) {
                        const size_t slot = slot_of(wave_results[wi].key);
                        const size_t ui = wave_results[wi].key.unit_index;
                        auto& out = outcomes[slot];
                        if (!out.deferred && !out.skipped) {
                            committed_results[slot] = std::move(wave_results[wi]);
                            diagnostics.AssignSlot(ui, out, committed_results[slot].diagnostics,
                                                   committed_results[slot].warnings);
                        }
                    }
                    diagnostics.RestoreSources();
                };

                // Index planned task slots by unit_index in exact decl order before deferred rounds
                // so materialization runs in topological batch order and never unit_index order.
                std::vector<std::vector<size_t>> unit_slots(program.units.size());
                for (size_t slot = 0; slot < keys.size(); ++slot) {
                    unit_slots[keys[slot].unit_index].push_back(slot);
                }

                total_stats.tasks += keys.size();
                const size_t batch_workers = body_policy.Workers(keys.size());
                total_stats.workers = std::max(total_stats.workers, batch_workers);
                const bool run_batch_serial = batch_workers <= 1;
                if (!run_batch_serial) {
                    run_wave(keys, total_stats);

                    // Materialize unique safe DeferredInstanceRequests in topological batch + decl
                    // order across up to 4 rounds. Failed/diagnostic materializations roll back and
                    // defer to serial Step 3 so nothing leaks pre-commit or swallows Stop{}.
                    std::set<std::string> materialized_keys;
                    std::set<std::string> failed_keys;
                    InstanceMaterializer materializer(program);
                    for (size_t round = 0; round < 4; ++round) {
                        std::vector<BodyTaskKey> next_keys;
                        for (const size_t ui : batch) {
                            for (const size_t slot : unit_slots[ui]) {
                                auto& out = outcomes[slot];
                                if (!out.deferred || out.defer_non_instance || !out.miss_request) {
                                    continue;
                                }
                                const std::string req_key = out.miss_request->canonical_key;
                                if (failed_keys.contains(req_key)) {
                                    out.defer_non_instance = true;
                                    out.miss_request.reset();
                                    continue;
                                }
                                if (materialized_keys.insert(req_key).second) {
                                    const auto& req = *out.miss_request;
                                    auto& u = *program.units[ui];
                                    const ScopedUnitVisit visiting(program, &u);
                                    if (!materializer.Try(u, req)) {
                                        failed_keys.insert(req_key);
                                        out.defer_non_instance = true;
                                        out.miss_request.reset();
                                        continue;
                                    }
                                }
                                next_keys.push_back(keys[slot]);
                            }
                        }
                        if (next_keys.empty()) {
                            break;
                        }
                        std::stable_sort(next_keys.begin(), next_keys.end());
                        ++total_stats.deferred_waves;
                        run_wave(next_keys, total_stats);
                    }
                }

                for (size_t index : batch) {
                    const ScopedUnitVisit visiting(program, program.units[index].get());
                    auto& unit = *program.units[index];
                    if (program.body_summaries) {
                        program.body_summaries->current = index;
                    }
                    const size_t unit_diag_start = unit.source->diagnostics.size();
                    prefix_captures[index].Restore(*unit.source);
                    adopt_failures(*unit.source, unit_diag_start);
                    if (prefix_captures[index].stopped) {
                        throw Stop{};
                    }
                    if (!prefix_captures[index].entered) {
                        continue;
                    }
                    const bool focused = checkers[index]->focused_cursor();
                    for (const size_t slot : unit_slots[index]) {
                        Function& fn = fn_for_key(keys[slot]);
                        if (run_batch_serial) {
                            if (!fn.const_fn && !fn.closure &&
                                (!keys[slot].is_synthesized || fn.default_body_template)) {
                                (void)checkers[index]->run_single_body_serial(fn, focused);
                            }
                            continue;
                        }
                        auto& out = outcomes[slot];
                        auto& br = committed_results[slot];
                        if (out.skipped) {
                            continue;
                        }
                        if (out.deferred) {
                            ++total_stats.fallbacks;
                            (void)checkers[index]->run_single_body_serial(fn, focused);
                            continue;
                        }
                        const size_t d0 = unit.source->diagnostics.size();
                        for (auto& d : br.diagnostics) {
                            unit.source->diagnostics.push_back(std::move(d));
                        }
                        for (auto& w : br.warnings) {
                            unit.source->warnings.push_back(std::move(w));
                        }
                        adopt_failures(*unit.source, d0);
                        checkers[index]->commit_worker_outcome(fn, out, br, true);
                        if (out.stopped) {
                            throw Stop{};
                        }
                        if (const size_t limit = error_limit();
                            limit != 0 && unit.source->diagnostics.size() >= limit) {
                            if (unit.source->diagnostics.back().code != "E0002") {
                                unit.source->fail("E0002", error_limit_note(limit),
                                                  unit.source->diagnostics.back().span);
                            }
                            throw Stop{};
                        }
                    }
                    checkers[index]->run_post_bodies(focused);
                    checkers[index]->check_void_calls();
                    CheckResultLayouts(program, unit, ActiveWorkerLayouts());
                    initial_base_symbol =
                        std::max(initial_base_symbol, checkers[index]->Symbols().NextId() + 1);
                }
                if (any_prefix_stopped) {
                    throw Stop{};
                }
            } // for batch : batches
        }
        std::vector<DeferredUnitChecks> deferred_checks;
        for (size_t index : phase_units.DependencyOrder()) {
            if (!checkers[index]) {
                continue;
            }
            deferred_checks.push_back(DeferredUnitChecks{
                program.units[index].get(),
                checkers[index]->const_for_reqs(),
                checkers[index]->generic_edges(),
                checkers[index]->static_assert_reqs(),
                checkers[index]->default_self_hits(),
                checkers[index]->concrete_calls(),
            });
        }
        CheckDeferredBodyObligations(program, phase_units, default_conformance_uses,
                                     deferred_checks);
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
        timed("constants", [&] { phases.constants(); });
        timed("signatures", [&] { phases.signatures(); });
        timed("layout_constants", [&] { phases.layout_constants(); });
        timed("layouts", [&] { phases.layouts(); });
        timed("propagate", [&] { phases.propagate(); });
        timed("traits", [&] { phases.traits(); });
        timed("annotations_declare", [&] { phases.annotations_declare(); });
        timed("bodies", [&] {
            BodyCheckRunStats local;
            phases.bodies(check_scope, stats ? *stats : local);
        });
        collect_consumed_surfaces(program);
        program.phases_complete = true;
    } catch (const Stop&) {
        merge_diagnostics(root, root_start, starts);
        spell_item_paths(program, root, root_start);
        throw;
    }
    merge_diagnostics(root, root_start, starts);
    spell_item_paths(program, root, root_start);
    if (root.diagnostics.size() > root_start) {
        throw Stop{};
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
            }
            dirty_checkers.push_back(std::move(checker));
        }
        for (const auto& checker : dirty_checkers) {
            checker->check_void_calls();
        }
        std::vector<std::span<const ConcreteGenericCall>> dirty_calls;
        dirty_calls.reserve(dirty_checkers.size());
        for (const auto& ch : dirty_checkers) {
            if (ch) {
                dirty_calls.push_back(ch->concrete_calls());
            }
        }
        CheckDirtyDeferredObligations(program, dirty_calls);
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
void resolve_receiver_view(Source& source, const Program& program, Function& f) {
    f.exported_receiver_view = {};
    if (!f.receiver_view_written) {
        return;
    }
    if (f.c_abi == Function::CAbi::Extern || !f.destructor_target.empty() || f.async_function ||
        f.closure) {
        source.fail("E0102", "this function kind cannot declare a field-scoped receiver view",
                    f.receiver_view_span);
    }
    if (!f.receiver || f.parameters.empty() || !f.parameters[0].type.reference() ||
        !f.parameters[0].type.element) {
        source.fail("E0201",
                    "a field-scoped receiver view `.{..}` requires a method with `self: &T` or "
                    "`self: &mut T`",
                    f.receiver_view_span);
    }
    const Structure* root_struct = receiver_view_struct(program, *f.parameters[0].type.element);
    if (!root_struct) {
        source.fail("E0102", "a field-scoped receiver view `.{..}` requires a struct receiver",
                    f.receiver_view_span);
    }
    if (root_struct->c_union || root_struct->c_opaque || root_struct->c_enum ||
        root_struct->ref_struct) {
        source.fail("E0102",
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
            source.fail(
                "E0201",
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
                source.fail("E0100", "type '" + current->name + "' has no field '" + seg + "'",
                            f.receiver_view_span);
            }
            entry.field_names.push_back(seg);
            entry.field_indices.push_back(found_idx);
            if (!last) {
                const Structure* next = receiver_view_struct(program, found_field->type);
                if (!next || next->c_union || next->c_opaque) {
                    source.fail("E0102", "cannot traverse field '" + seg + "' in a receiver view",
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
void collect_consumed_surfaces(const Program& program) {
    surface::CollectDependencies(program, [](const Program& checked, size_t unit) {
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
