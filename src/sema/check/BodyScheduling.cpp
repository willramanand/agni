#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <ios>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace Agni {

void Checker::check_void_calls() {
    value_requirements.publish();
    for (const auto& site : void_calls) {
        recover_nonthrowing(s, [&] {
            const auto& call = *site.call;
            for (size_t i = 0; i < call.args.size(); ++i) {
                const auto& req = call.generic->generics[i].requires_value;
                if (req && call.args[i].name == "void") {
                    const auto* callback = site.CallbackFor(i);
                    const VoidResultUse context(program, s, callback ? callback->use : site.use,
                                                callback ? callback->bound : nullptr,
                                                site.declaration);
                    VoidResultUse::Fail(program, *req->unit->source, req->span, req->kind);
                    return;
                }
            }
        });
        if (aborted()) {
            return;
        }
    }
}
void Checker::check_bench_signature(const Function& f) {
    if (f.parameters.size() != 1 || f.parameters[0].type.form != Type::MutableReference ||
        !f.parameters[0].type.element || f.parameters[0].type.element->form != Type::Named) {
        fail_nonthrowing(s, "E0880", "a bench takes one parameter `(b: &mut std::test::Bencher)`",
                         f.span);
        return;
    }
    if (!program.is_lang_item(LangItem::Bencher, *f.parameters[0].type.element)) {
        fail_nonthrowing(s, "E0880", "a bench parameter must have type `&mut std::test::Bencher`",
                         f.parameters[0].span);
        return;
    }
}
bool Checker::run_single_body_serial(Function& f, bool focused) {
    if (ClosureNeedsInference(f) || checked_closures.contains(f.name)) {
        return true; // Checked at the literal, after rewriting any captures.
    }
    if (f.builtin && !unit.shipped_std) {
        fail_nonthrowing(s, "E0801", "@runtime::builtin attaches to fn declarations in shipped std",
                         f.span);
        return false;
    }
    if (!unit.shipped_std) {
        for (const auto& a : f.annotations) {
            if (a.space == "runtime" && a.name == "print") {
                fail_nonthrowing(s, "E0801",
                                 "@runtime::print attaches to fn declarations in shipped std",
                                 a.span);
                return false;
            }
        }
    }
    if (!f.target_features.empty()) {
        recover_nonthrowing(s, [&] { target_feature_declaration(f); });
        if (aborted()) {
            return false;
        }
    }
    if (f.bench && !f.poisoned) {
        check_bench_signature(f);
        if (aborted()) {
            return false;
        }
    }
    if (f.poisoned || f.partial_body || f.c_abi == Function::CAbi::Extern || f.builtin) {
        return true; // R6a.1: an `extern C fn` (or a builtin) has no body to check
    }
    if (unit.shipped_std && f.lazy_body.m_End != 0) {
        return true; // L5.3 Part 2: declaration-only std body left unparsed
    }
    if (focused && !f.const_fn &&
        !(f.body && f.body->span.m_Start <= *program.resolutions->probe_focus &&
          *program.resolutions->probe_focus <= f.body->span.m_End)) {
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
    const auto reports = s.m_Diagnostics.size() + s.m_Warnings.size();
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
    const bool checked = recover_nonthrowing(s, [&] { body(f); });
    if (aborted()) {
        return false;
    }
    if (f.const_fn && checked) {
        recover_nonthrowing(s, [&] { const_fn_subset(f); });
        if (aborted()) {
            return false;
        }
    }
    if (plain && summaries->current < summaries->tainted.size()) {
        const uint64_t reg_delta = registry_effect_mark(program) - reg_start;
        const uint64_t non_replayable = program.body_effects - fx_start;
        const size_t report_delta = (s.m_Diagnostics.size() + s.m_Warnings.size()) - reports;
        const bool untracked_registry = (reg_delta != summaries->scope_reg_delta) &&
                                        non_replayable == 0 && report_delta == 0 && checked &&
                                        !summaries->capture_failed;
        if (untracked_registry && options_.m_VerifySummaryEffects) {
            std::fprintf(stderr, "internal error: untracked body effect in plain function '%s'\n",
                         f.link_name.c_str());
            std::fflush(stderr);
            std::abort();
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
        recover_nonthrowing(s, [&] {
            auto it = functions.find("main");
            if (it == functions.end()) {
                fail_nonthrowing(
                    s, "E0107",
                    "executable requires fn main() or fn main(): <integer> (either may add "
                    "fails E)",
                    {0, 0});
                return;
            }
            auto& f = *it->second;
            if (f.poisoned) {
                record_poisoned();
                return;
            }
            const bool status = f.result.form == Type::Named && f.result.integer();
            if (!f.parameters.empty() || !f.generics.empty() ||
                (f.result.name != "void" && !status)) {
                fail_nonthrowing(
                    s, "E0107",
                    "main must take no parameters and return void or an integer type "
                    "(either may add fails E)",
                    f.span);
                return;
            }
        });
        if (aborted()) {
            return;
        }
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
            if (aborted()) {
                return;
            }
        }
    }
    check_user_annotations(target_mask_text);
    if (aborted()) {
        return;
    }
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
            if (aborted()) {
                return;
            }
        }
    }
    for (auto& g : module.globals) {
        if (g.is_static && !g.poisoned && !recover_nonthrowing(s, [&] {
                const Unwind restore(*this);
                static_value(g);
            })) {
            if (aborted()) {
                return;
            }
            g.poisoned = true;
        }
    }
    (void)reexport_homes();
}

void Checker::run_post_bodies(bool focused) {
    for (auto& f : module.functions) {
        if (!f.const_fn && f.closure) {
            (void)run_single_body_serial(f, focused);
            if (aborted()) {
                return;
            }
        }
    }
    if (!focused) {
        for (auto& assertion : module.static_asserts) {
            const Unwind restore(*this);
            recover_nonthrowing(s, [&] { static_assertion(assertion.expr, true); });
            if (aborted()) {
                return;
            }
        }
    }
}

void Checker::run(bool executable) {
    run_serial_prefix(executable);
    if (aborted()) {
        return;
    }
    const bool focused = focused_cursor();
    for (auto& f : module.functions) {
        if (!f.const_fn && !f.closure) {
            (void)run_single_body_serial(f, focused);
            if (aborted()) {
                return;
            }
        }
    }
    for (auto& fp : module.synthesized_methods) {
        if (fp->default_body_template && !fp->const_fn) {
            (void)run_single_body_serial(*fp, focused);
            if (aborted()) {
                return;
            }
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
        (parent.unit.shipped_std && orig.lazy_body.m_End != 0) || orig.summary_skipped) {
        out.skipped = true;
        return out;
    }

    Source worker_source;
    worker_source.m_Path = parent.s.m_Path;
    worker_source.m_Text = parent.s.m_Text;
    worker_source.m_LineStarts = parent.s.m_LineStarts;
    worker_source.m_IndexedSize = parent.s.m_IndexedSize;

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

    if (orig.builtin && !parent.unit.shipped_std) {
        worker.fail_nonthrowing(
            worker_source, "E0801",
            "@runtime::builtin attaches to fn declarations in shipped std", orig.span);
    }
    if (!worker.aborted() && !parent.unit.shipped_std) {
        for (const auto& a : orig.annotations) {
            if (a.space == "runtime" && a.name == "print") {
                worker.fail_nonthrowing(
                    worker_source, "E0801",
                    "@runtime::print attaches to fn declarations in shipped std", a.span);
                break;
            }
        }
    }
    if (!worker.aborted() && !orig.target_features.empty()) {
        worker.recover_nonthrowing(worker_source,
                                   [&] { worker.target_feature_declaration(orig); });
    }
    if (!worker.aborted() && orig.bench && !orig.poisoned) {
        worker.check_bench_signature(orig);
    }
    if (!worker.aborted()) {
        const Unwind restore(worker);
        out.checked =
            worker.recover_nonthrowing(worker_source, [&] { worker.body(*draft); });
    }
    if (worker.bail_kind() == BailKind::Deferred) {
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
    }
    if (worker.bail_kind() == BailKind::Stop ||
        worker.bail_kind() == BailKind::Cancelled) {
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

    out.diag_count = worker_source.m_Diagnostics.size();
    out.warn_count = worker_source.m_Warnings.size();
    for (auto& d : worker_source.m_Diagnostics) {
        br.RecordDiagnostic(std::move(d));
    }
    for (auto& w : worker_source.m_Warnings) {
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
            out << Agni::display_type(type);
            const auto& variants = en->second->variants;
            if (v.bits >= 0 && v.bits < static_cast<Wide>(variants.size())) {
                out << '.' << variants[static_cast<size_t>(v.bits)].name;
            }
            return;
        }
        if (const auto st = program.structures->find(type.name);
            st != program.structures->end()) {
            const Structure& structure = *st->second;
            out << Agni::display_type(type) << " {";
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
        if (aborted()) {
            scopes.Pop();
            return;
        }
    }
    // An unsafe fn body is not an unsafe block (D556); the caller's depth comes back after.
    const DepthRestore depth(unsafe_depth, 0);
    for (auto& p : f.parameters) {
        p.symbol = symbols_.Bind(p.name, p.type, p.mutable_binding, p.span);
    }
    const auto first_edge = generic_call_edges.size();
    bool returns = statement(*f.body, false);
    if (aborted()) {
        scopes.Pop();
        return;
    }
    if (f.async_function && f.closure && !f.async_op) {
        if (f.result.form == Type::Named && f.result.name.empty()) {
            f.result = canonical_type("void");
        }
        async_signature(f);
        if (aborted()) {
            scopes.Pop();
            return;
        }
    }
    current_function = nullptr;
    if (!f.generics.empty() && !program.navigating && !active_body_ctx) {
        value_requirements.record(program, unit, f,
                                  std::span(generic_call_edges).subspan(first_edge));
    }
    if (f.never_result && !returns) {
        fail_nonthrowing(
            s, "E0815",
            "a `never` function can reach the end of its body; end every path in a call to "
            "a `never` function or a literal while (true) without break",
            f.span);
        scopes.Pop();
        return;
    }
    if (f.result.name != "void" && !returns) {
        fail_nonthrowing(s, "E0108",
                         "non-void function must return on every path (only a literal while "
                         "(true) without break never completes)",
                         f.span);
        scopes.Pop();
        return;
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
            recover_nonthrowing(s, [&] { symbols_.BindForeign(g); });
        } else if (g.is_static) {
            recover_nonthrowing(s, [&] { symbols_.BindStatic(g, g.name, g.span); });
        }
        if (aborted()) {
            return;
        }
    }
    for (const auto& [name, symbol] : unit.imported_symbols) {
        if (symbol.kind != Unit::ImportedSymbol::Static) {
            continue;
        }
        for (const auto& g : program.units[symbol.unit]->module.globals) {
            if (g.is_static && g.name == symbol.name && !g.poisoned) {
                recover_nonthrowing(s, [&] { symbols_.BindStatic(g, name, symbol.import_span); });
                if (aborted()) {
                    return;
                }
            }
        }
    }
    user_annotations_checked = true;
}

void Checker::check_plain_body(Function& f) {
    if (aborted()) {
        return;
    }
    if (f.builtin && !unit.shipped_std) {
        fail_nonthrowing(s, "E0801", "@runtime::builtin attaches to fn declarations in shipped std",
                         f.span);
        return;
    }
    if (!unit.shipped_std) {
        for (const auto& a : f.annotations) {
            if (a.space == "runtime" && a.name == "print") {
                fail_nonthrowing(s, "E0801",
                                 "@runtime::print attaches to fn declarations in shipped std",
                                 a.span);
                return;
            }
        }
    }
    if (!f.target_features.empty()) {
        recover_nonthrowing(s, [&] { target_feature_declaration(f); });
        if (aborted()) {
            return;
        }
    }
    if (f.bench && !f.poisoned) {
        check_bench_signature(f);
        if (aborted()) {
            return;
        }
    }
    if (f.poisoned || f.partial_body || f.c_abi == Function::CAbi::Extern || f.builtin) {
        return;
    }
    if (unit.shipped_std && f.lazy_body.m_End != 0) {
        return; // L5.3 Part 2: declaration-only std body left unparsed
    }
    const Unwind restore(*this);
    recover_nonthrowing(s, [&] { body(f); });
}

std::expected<void, SummaryStale> Checker::schedule_bodies(
    Program& program, const PhaseUnits& phase_units,
    std::vector<std::unique_ptr<Checker>>& checkers, DeclarationRecovery& recovery,
    AssociatedChecks& associated_checks,
    std::vector<DefaultConformanceUse>& default_conformance_uses, CheckIndex& check_scope,
    BodyCheckRunStats& total_stats, const PassReport* report, bool executable) {
    auto prepare_unit_bodies = [&](Unit& unit, size_t index) -> bool {
        CheckBodySignatures(program, unit, recovery);
        if (recovery.stopped()) {
            return true;
        }
        if (program.body_summaries) {
            if (const auto entered =
                    program.body_summaries->EnterUnit(program, index, ParseLazyBody);
                !entered) {  // P2 b4
                program.body_summaries->stale = true;
                return false;
            }
        }
        return true;
    };
    program.checking_phase = Program::phase_bodies;
    check_scope.PrepareBodies();
    program.nominal_contains_array = std::make_unique<StringUnorderedMap<bool>>();
    if (program.structures && program.enumerations) {
        program.nominal_contains_array->reserve(program.structures->size() +
                                                program.enumerations->size());
    }
    associated_checks.CheckMarkers(program);
    if (HasThreadBail()) {
        const ThreadBailKind bail = CurrentThreadBail();
        recovery.Stop(bail);
        if (bail != ThreadBailKind::Cancelled) {
            ClearThreadBail();
        }
        return {};
    }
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
            auto action = replay->Apply(fx, unit_idx);
            if (HasThreadBail()) {
                if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
                    ClearThreadBail();
                }
                return false;
            }
            if (auto* call = std::get_if<ReplayGenericCall>(&action)) {
                if (unit_idx < checkers.size() && checkers[unit_idx]) {
                    checkers[unit_idx]->replay_concrete_generic_call(
                        call->callee, std::move(call->args), call->use, call->callee->span);
                    if (checkers[unit_idx]->aborted()) {
                        if (checkers[unit_idx]->bail_kind() != ThreadBailKind::Cancelled) {
                            checkers[unit_idx]->clear_bail();
                        }
                        return false;
                    }
                }
                return true;
            }
            if (auto* op = std::get_if<ReplayAsyncOperation>(&action)) {
                if (op->owner >= checkers.size() || !checkers[op->owner]) {
                    return false;
                }
                auto& owner = *owner_.units[op->owner];
                EnsureAsyncOperation(owner_, owner, *owner.source, *op->target);
                if (HasThreadBail()) {
                    if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
                        ClearThreadBail();
                    }
                    return false;
                }
                return true;
            }
            if (const auto* ok = std::get_if<bool>(&action)) {
                return *ok;
            }
            return false;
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
    const auto* progress = report ? report->m_Progress : nullptr;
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
                          !ThreadScopesBound();
    const auto body_policy = eligible ? ReadBodyWorkerPolicy() : BodyWorkerPolicy{false, 0};
    const bool allow_parallel = body_policy.Workers(order.size() * 8 + 16) > 1;
    std::vector<BodyTaskKey> planned_tasks;
    size_t planned_workers = 1;
    if (allow_parallel) {
        auto planned_res = PlanBodyTasks(program, order, 1, 1 << 16, true);
        if (!planned_res) {
            std::fprintf(stderr, "internal error: %s\n", planned_res.error().c_str());
            std::fflush(stderr);
            std::abort();
        }
        planned_tasks = std::move(*planned_res);
        planned_workers = body_policy.Workers(planned_tasks.size());
    }
    if (planned_workers <= 1) {
        for (size_t index : order) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            auto& unit = *program.units[index];
            const PassStep step(progress, unit.module.name);
            if (!prepare_unit_bodies(unit, index)) {
                return std::unexpected(SummaryStale{});
            }
            if (recovery.stopped()) {
                return {};
            }
            checkers[index]->run(executable && index == 0);
            if (checkers[index]->aborted()) {
                recovery.Stop(SemaBailKind::Stop);
                return {};
            }
            // The next unit's summary key reads its imports' interfaces.
            checkers[index]->check_void_calls();
            if (checkers[index]->aborted()) {
                recovery.Stop(SemaBailKind::Stop);
                return {};
            }
            CheckResultLayouts(program, unit, ActiveWorkerLayouts());
            if (HasThreadBail()) {
                const ThreadBailKind bail = CurrentThreadBail();
                recovery.Stop(bail);
                if (bail != ThreadBailKind::Cancelled) {
                    ClearThreadBail();
                }
                return {};
            }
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
                const size_t diag_start = unit.source->m_Diagnostics.size();
                const size_t warn_start = unit.source->m_Warnings.size();
                if (!prepare_unit_bodies(unit, index)) {
                    return std::unexpected(SummaryStale{});
                }
                if (recovery.stopped()) {
                    prefix_captures[index].stopped = true;
                    any_prefix_stopped = true;
                } else {
                    checkers[index]->run_serial_prefix(executable && index == 0);
                    if (checkers[index]->aborted()) {
                        if (checkers[index]->bail_kind() != ThreadBailKind::Cancelled) {
                            checkers[index]->clear_bail();
                        }
                        prefix_captures[index].stopped = true;
                        any_prefix_stopped = true;
                    } else {
                        prefix_captures[index].entered = true;
                        initial_base_symbol = std::max(
                            initial_base_symbol, checkers[index]->Symbols().NextId() + 1);
                    }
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
            auto keys_res =
                PlanBodyTasks(program, active_units, initial_base_symbol, 1 << 16, true);
            if (!keys_res) {
                std::fprintf(stderr, "internal error: %s\n", keys_res.error().c_str());
                std::fflush(stderr);
                std::abort();
            }
            std::vector<BodyTaskKey> keys = std::move(*keys_res);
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
                const size_t unit_diag_start = unit.source->m_Diagnostics.size();
                prefix_captures[index].Restore(*unit.source);
                AdoptFailures(*unit.source, unit_diag_start);
                if (prefix_captures[index].stopped) {
                    recovery.Stop(SemaBailKind::Stop);
                    return {};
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
                            if (checkers[index]->aborted()) {
                                recovery.Stop(SemaBailKind::Stop);
                                return {};
                            }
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
                        if (checkers[index]->aborted()) {
                            recovery.Stop(SemaBailKind::Stop);
                            return {};
                        }
                        continue;
                    }
                    const size_t d0 = unit.source->m_Diagnostics.size();
                    for (auto& d : br.diagnostics) {
                        unit.source->m_Diagnostics.push_back(std::move(d));
                    }
                    for (auto& w : br.warnings) {
                        unit.source->m_Warnings.push_back(std::move(w));
                    }
                    AdoptFailures(*unit.source, d0);
                    checkers[index]->commit_worker_outcome(fn, out, br, true);
                    if (out.stopped) {
                        recovery.Stop(SemaBailKind::Stop);
                        return {};
                    }
                    if (const size_t limit = ErrorLimit();
                        limit != 0 && unit.source->m_Diagnostics.size() >= limit) {
                        if (unit.source->m_Diagnostics.back().m_Code != "E0002") {
                            FailNonThrowing(*unit.source, "E0002", ErrorLimitNote(limit),
                                            unit.source->m_Diagnostics.back().m_Span);
                        }
                        recovery.Stop(SemaBailKind::Stop);
                        return {};
                    }
                }
                checkers[index]->run_post_bodies(focused);
                if (checkers[index]->aborted()) {
                    recovery.Stop(SemaBailKind::Stop);
                    return {};
                }
                checkers[index]->check_void_calls();
                if (checkers[index]->aborted()) {
                    recovery.Stop(SemaBailKind::Stop);
                    return {};
                }
                CheckResultLayouts(program, unit, ActiveWorkerLayouts());
                if (HasThreadBail()) {
                    const ThreadBailKind bail = CurrentThreadBail();
                    recovery.Stop(bail);
                    if (bail != ThreadBailKind::Cancelled) {
                        ClearThreadBail();
                    }
                    return {};
                }
                initial_base_symbol =
                    std::max(initial_base_symbol, checkers[index]->Symbols().NextId() + 1);
            }
            if (any_prefix_stopped) {
                recovery.Stop(SemaBailKind::Stop);
                return {};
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
    if (HasThreadBail()) {
        const ThreadBailKind bail = CurrentThreadBail();
        recovery.Stop(bail);
        if (bail != ThreadBailKind::Cancelled) {
            ClearThreadBail();
        }
        return {};
    }
    return {};
}

}  // namespace Agni
