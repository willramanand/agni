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
            for (size_t i = 0; i < call.m_Args.size(); ++i) {
                const auto& req = call.m_Generic->m_Generics[i].m_RequiresValue;
                if (req && call.m_Args[i].m_Name == "void") {
                    const auto* callback = site.CallbackFor(i);
                    const VoidResultUse context(program, s, callback ? callback->use : site.use,
                                                callback ? callback->bound : nullptr,
                                                site.declaration);
                    VoidResultUse::Fail(program, *req->m_Unit->m_Source, req->m_Span, req->m_Kind);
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
    if (f.m_Parameters.size() != 1 || f.m_Parameters[0].m_Type.m_Form != Type::Form::MutableReference ||
        !f.m_Parameters[0].m_Type.m_Element || f.m_Parameters[0].m_Type.m_Element->m_Form != Type::Form::Named) {
        fail_nonthrowing(s, "E0880", "a bench takes one parameter `(b: &mut std::test::Bencher)`",
                         f.m_Span);
        return;
    }
    if (!program.IsLangItem(LangItem::Bencher, *f.m_Parameters[0].m_Type.m_Element)) {
        fail_nonthrowing(s, "E0880", "a bench parameter must have type `&mut std::test::Bencher`",
                         f.m_Parameters[0].m_Span);
        return;
    }
}
bool Checker::run_single_body_serial(Function& f, bool focused) {
    if (ClosureNeedsInference(f) || checked_closures.contains(f.m_Name)) {
        return true; // Checked at the literal, after rewriting any captures.
    }
    if (f.m_Builtin && !unit.m_ShippedStd) {
        fail_nonthrowing(s, "E0801", "@runtime::builtin attaches to fn declarations in shipped std",
                         f.m_Span);
        return false;
    }
    if (!unit.m_ShippedStd) {
        for (const auto& a : f.m_Annotations) {
            if (a.m_Space == "runtime" && a.m_Name == "print") {
                fail_nonthrowing(s, "E0801",
                                 "@runtime::print attaches to fn declarations in shipped std",
                                 a.m_Span);
                return false;
            }
        }
    }
    if (!f.m_TargetFeatures.empty()) {
        recover_nonthrowing(s, [&] { target_feature_declaration(f); });
        if (aborted()) {
            return false;
        }
    }
    if (f.m_Bench && !f.m_Poisoned) {
        check_bench_signature(f);
        if (aborted()) {
            return false;
        }
    }
    if (f.m_Poisoned || f.m_PartialBody || f.m_CAbi == Function::CAbi::Extern || f.m_Builtin) {
        return true; // R6a.1: an `extern C fn` (or a builtin) has no body to check
    }
    if (unit.m_ShippedStd && f.m_LazyBody.m_End != 0) {
        return true; // L5.3 Part 2: declaration-only std body left unparsed
    }
    if (focused && !f.m_ConstFn &&
        !(f.m_Body && f.m_Body->m_Span.m_Start <= *program.m_Resolutions->m_ProbeFocus &&
          *program.m_Resolutions->m_ProbeFocus <= f.m_Body->m_Span.m_End)) {
        ++program.m_Resolutions->m_ProbeBodiesSkipped;
        return true;
    }
    auto* const summaries = program.m_BodySummaries;
    const bool plain = summaries && SummaryPlainFunction(f);
    if (plain && f.m_SummarySkipped) {
        return true;
    }
    const uint64_t reg_start = plain ? registry_effect_mark(program) : 0;
    const uint64_t fx_start = plain ? program.m_BodyEffects : 0;
    const auto reports = s.m_Diagnostics.size() + s.m_Warnings.size();
    struct PlainBodyScope {
        BodySummaries* summaries = nullptr;
        PlainBodyScope(BodySummaries* bs, bool active, const std::string& fn_link) {
            if (!active) {
                return;
            }
            summaries = bs;
            summaries->m_PendingEffects.clear();
            summaries->m_CurrentPlainFn = fn_link;
            summaries->m_CaptureFailed = fn_link.empty();
            summaries->m_EffectScopeDepth = 0;
            summaries->m_ScopeEntryReg = 0;
            summaries->m_ScopeRegDelta = 0;
            summaries->m_RecordingPlain = true;
            if (summaries->m_Trace) {
                summaries->m_ActiveEffects = {};
            }
        }
        ~PlainBodyScope() {
            if (summaries) {
                summaries->m_RecordingPlain = false;
                summaries->m_CurrentPlainFn.clear();
            }
        }
    } plain_scope(summaries, plain, f.m_LinkName);
    const Unwind restore(*this);
    const bool checked = recover_nonthrowing(s, [&] { body(f); });
    if (aborted()) {
        return false;
    }
    if (f.m_ConstFn && checked) {
        recover_nonthrowing(s, [&] { const_fn_subset(f); });
        if (aborted()) {
            return false;
        }
    }
    if (plain && summaries->m_Current < summaries->m_Tainted.size()) {
        const uint64_t reg_delta = registry_effect_mark(program) - reg_start;
        const uint64_t non_replayable = program.m_BodyEffects - fx_start;
        const size_t report_delta = (s.m_Diagnostics.size() + s.m_Warnings.size()) - reports;
        const bool untracked_registry = (reg_delta != summaries->m_ScopeRegDelta) &&
                                        non_replayable == 0 && report_delta == 0 && checked &&
                                        !summaries->m_CaptureFailed;
        if (untracked_registry && options_.m_VerifySummaryEffects) {
            std::fprintf(stderr, "internal error: untracked body effect in plain function '%s'\n",
                         f.m_LinkName.c_str());
            std::fflush(stderr);
            std::abort();
        }
        const bool committed = !untracked_registry && non_replayable == 0 &&
                               report_delta == 0 && checked && !summaries->m_CaptureFailed &&
                               summaries->CommitPendingEffects(summaries->m_Current);
        if (!committed) {
            summaries->m_PendingEffects.clear();
            summaries->m_Tainted[summaries->m_Current] = 1;
            if (summaries->m_Trace) {
                auto effects = summaries->m_ActiveEffects;
                if (report_delta != 0) {
                    effects.Add(SummaryEffect::Diagnostic);
                }
                if (untracked_registry || !effects.m_Kinds.any()) {
                    effects.Add(SummaryEffect::Registry);
                }
                summaries->m_Observations[summaries->m_Current].Record(f, effects);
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
            if (f.m_Poisoned) {
                record_poisoned();
                return;
            }
            const bool status = f.m_Result.m_Form == Type::Form::Named && f.m_Result.Integer();
            if (!f.m_Parameters.empty() || !f.m_Generics.empty() ||
                (f.m_Result.m_Name != "void" && !status)) {
                fail_nonthrowing(
                    s, "E0107",
                    "main must take no parameters and return void or an integer type "
                    "(either may add fails E)",
                    f.m_Span);
                return;
            }
        });
        if (aborted()) {
            return;
        }
    }
    std::vector<Function*> const_fns;
    for (auto& f : module.m_Functions) {
        if (f.m_ConstFn) {
            const_fns.push_back(&f);
            if (!f.m_LinkName.empty()) {
                program.m_ConstFunctions[f.m_LinkName] = &f;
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
        if (const auto mb = meta_builtin_name(ex.m_Text);
            mb && (*mb == "of" || *mb == "annotation" || *mb == "has_annotation")) {
            return true;
        }
        if (ex.m_Kind == Expr::Kind::PointerMethod &&
            (ex.m_Text == "meta_fn_annotation" || ex.m_Text == "meta_fn_has_annotation")) {
            return true;
        }
        for (const auto& a : ex.m_Args) {
            if (a && self_expr(self_expr, *a)) {
                return true;
            }
        }
        for (const auto& arm : ex.m_Arms) {
            for (const E* p : {&arm->m_Guard, &arm->m_Expr}) {
                if (*p && self_expr(self_expr, **p)) {
                    return true;
                }
            }
        }
        return false;
    };
    auto has_meta_stmt = [&](const auto& self_stmt, const Stmt& st) -> bool {
        if (st.m_Kind == Stmt::Kind::ConstFor) {
            return true;
        }
        for (const E* p : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
            if (*p && has_meta_stmt_or_call(has_meta_stmt_or_call, **p)) {
                return true;
            }
        }
        if (st.m_Expr) {
            for (const auto& arm : st.m_Expr->m_Arms) {
                if (arm->m_Body && self_stmt(self_stmt, *arm->m_Body)) {
                    return true;
                }
            }
        }
        for (const auto& child : st.m_Statements) {
            if (child && self_stmt(self_stmt, *child)) {
                return true;
            }
        }
        for (const S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment}) {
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
            if (cf->m_Body && has_meta_stmt(has_meta_stmt, *cf->m_Body)) {
                meta_const_fns.insert(cf->m_Name);
            }
        }
        // Transitive closure over calls between const_fns.
        for (bool grew = !meta_const_fns.empty(); grew;) {
            grew = false;
            for (const Function* cf : const_fns) {
                if (meta_const_fns.contains(cf->m_Name) || !cf->m_Body) {
                    continue;
                }
                std::vector<std::string> calls, names;
                spelled(*cf->m_Body, calls, names);
                for (const std::string& callee : calls) {
                    if (meta_const_fns.contains(callee)) {
                        meta_const_fns.insert(cf->m_Name);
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
                bool needs_ua = has_meta_stmt_or_call(has_meta_stmt_or_call, *constant->m_Expr);
                if (!needs_ua) {
                    std::vector<std::string> calls, names;
                    spelled(*constant->m_Expr, calls, names);
                    for (const auto& c : calls) {
                        if (meta_const_fns.contains(c)) {
                            needs_ua = true;
                            break;
                        }
                        if (const auto found_fn = functions.find(c);
                            found_fn != functions.end() && found_fn->second->m_Body &&
                            has_meta_stmt(has_meta_stmt, *found_fn->second->m_Body)) {
                            needs_ua = true;
                            break;
                        }
                        if (const auto sel = FindModuleMember(program, unit, c)) {
                            for (const auto& rf : sel->first->m_Functions) {
                                if (rf.m_Name == sel->second && rf.m_Body &&
                                    has_meta_stmt(has_meta_stmt, *rf.m_Body)) {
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
                    deferred_names.insert(constant->m_Name);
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
    for (const auto& st : module.m_Structures) {
        if (!st.m_Generics.empty() && !st.m_UserAnnotations.empty()) {
            any_struct_ua = true;
            break;
        }
        if (!st.m_Generics.empty()) {
            for (const auto& fl : st.m_Fields) {
                if (!fl.m_UserAnnotations.empty()) {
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
        for (auto& instance : program.m_StructureInstances) {
            if (instance->m_InstanceOf && instance->m_InstanceOf->m_ModuleName == module.m_Name) {
                CopyInstanceAnnotations(*instance, *instance->m_InstanceOf);
            }
        }
    }
    bool any_enum_ua = false;
    for (const auto& en : module.m_Enumerations) {
        if (!en.m_Generics.empty() && !en.m_UserAnnotations.empty()) {
            any_enum_ua = true;
            break;
        }
        if (!en.m_Generics.empty()) {
            for (const auto& v : en.m_Variants) {
                if (!v.m_UserAnnotations.empty()) {
                    any_enum_ua = true;
                    break;
                }
                for (const auto& fl : v.m_Fields) {
                    if (!fl.m_UserAnnotations.empty()) {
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
        for (auto& instance : program.m_EnumerationInstances) {
            if (instance->m_InstanceOf && instance->m_InstanceOf->m_ModuleName == module.m_Name) {
                CopyInstanceAnnotations(*instance, *instance->m_InstanceOf);
            }
        }
    }
    // Fold concrete meta annotation queries that appeared in const_fn bodies before
    // check_user_annotations ran so runtime calls to non-generic const fns work cleanly.
    auto resolve_deferred_expr = [&](const auto& self_ex, E& ex) -> void {
        if (!ex) {
            return;
        }
        for (auto& a : ex->m_Args) {
            self_ex(self_ex, a);
        }
        for (auto& arm : ex->m_Arms) {
            self_ex(self_ex, arm->m_Guard);
            self_ex(self_ex, arm->m_Expr);
        }
        if (ex->m_Kind == Expr::Kind::PointerMethod &&
            (ex->m_Text == "meta_fn_annotation" || ex->m_Text == "meta_fn_has_annotation") &&
            !TypeMentionsParameter(ex->m_CastType)) {
            for (const auto& u : program.m_Units) {
                for (const auto& fn_item : u->m_Module.m_Functions) {
                    if (fn_item.m_LinkName == ex->m_LinkName) {
                        const Type ann_copy = ex->m_CastType;
                        fold_meta_fn_query(ex, ex->m_Text == "meta_fn_has_annotation", fn_item,
                                           ann_copy);
                        return;
                    }
                }
            }
        }
        if (ex->m_Kind == Expr::Kind::Call && ex->m_InstanceCall && ex->m_InstanceCall->m_Generic &&
            ex->m_InstanceCall->m_Generic->m_Builtin) {
            if (program.BuiltinFamily(*ex->m_InstanceCall->m_Generic) == BuiltinFamily::Meta &&
                (ex->m_InstanceCall->m_Generic->m_Name == "Type.annotation" ||
                 ex->m_InstanceCall->m_Generic->m_Name == "Type.has") &&
                !ex->m_Args.empty() && ex->m_InstanceCall->m_Args.size() >= 2) {
                const auto recv = program.m_Structures->find(ex->m_Args[0]->m_Type.m_Name.Str());
                if (recv != program.m_Structures->end() && !recv->second->m_InstanceArgs.empty()) {
                    const Type target = recv->second->m_InstanceArgs[0];
                    const Type ann = ex->m_InstanceCall->m_Args[1];
                    if (!TypeMentionsParameter(target) && !TypeMentionsParameter(ann)) {
                        fold_meta_type_query(ex, ex->m_InstanceCall->m_Generic->m_Name, target,
                                             &ann);
                    }
                }
            }
        }
    };
    auto resolve_deferred_stmt = [&](const auto& self_st, Stmt& st) -> void {
        for (E* p : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
            if (*p) {
                resolve_deferred_expr(resolve_deferred_expr, *p);
            }
        }
        if (st.m_Expr) {
            for (auto& arm : st.m_Expr->m_Arms) {
                if (arm->m_Body) {
                    self_st(self_st, *arm->m_Body);
                }
            }
        }
        for (auto& child : st.m_Statements) {
            if (child) {
                self_st(self_st, *child);
            }
        }
        for (S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment}) {
            if (*child) {
                self_st(self_st, **child);
            }
        }
    };
    for (Function* cf : const_fns) {
        if (cf->m_Body) {
            resolve_deferred_stmt(resolve_deferred_stmt, *cf->m_Body);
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
    for (auto& g : module.m_Globals) {
        if (g.m_IsStatic && !g.m_Poisoned && !recover_nonthrowing(s, [&] {
                const Unwind restore(*this);
                static_value(g);
            })) {
            if (aborted()) {
                return;
            }
            g.m_Poisoned = true;
        }
    }
    (void)reexport_homes();
}

void Checker::run_post_bodies(bool focused) {
    for (auto& f : module.m_Functions) {
        if (!f.m_ConstFn && f.m_Closure) {
            (void)run_single_body_serial(f, focused);
            if (aborted()) {
                return;
            }
        }
    }
    if (!focused) {
        for (auto& assertion : module.m_StaticAsserts) {
            const Unwind restore(*this);
            recover_nonthrowing(s, [&] { static_assertion(assertion.m_Expr, true); });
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
    for (auto& f : module.m_Functions) {
        if (!f.m_ConstFn && !f.m_Closure) {
            (void)run_single_body_serial(f, focused);
            if (aborted()) {
                return;
            }
        }
    }
    for (auto& fp : module.m_SynthesizedMethods) {
        if (fp->m_DefaultBodyTemplate && !fp->m_ConstFn) {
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
    if (orig.m_ConstFn || orig.m_Closure || (is_synthesized && !orig.m_DefaultBodyTemplate)) {
        out.skipped = true;
        return out;
    }
    if (orig.m_Poisoned || orig.m_PartialBody || orig.m_CAbi == Function::CAbi::Extern ||
        (orig.m_Builtin && parent.unit.m_ShippedStd) ||
        (parent.unit.m_ShippedStd && orig.m_LazyBody.m_End != 0) || orig.m_SummarySkipped) {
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
    auto* const summaries = parent.program.m_BodySummaries;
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
    ctx.base_alias_result_positions = parent.program.m_AliasResultPositions;
    if (plain) {
        ctx.recording_plain = true;
        ctx.current_plain_fn = orig.m_LinkName;
        ctx.capture_failed = orig.m_LinkName.empty();
        ctx.trace_effects = summaries->m_Trace;
    }

    const ScopedWorkerContext ctx_guard(ctx);

    if (orig.m_Builtin && !parent.unit.m_ShippedStd) {
        worker.fail_nonthrowing(
            worker_source, "E0801",
            "@runtime::builtin attaches to fn declarations in shipped std", orig.m_Span);
    }
    if (!worker.aborted() && !parent.unit.m_ShippedStd) {
        for (const auto& a : orig.m_Annotations) {
            if (a.m_Space == "runtime" && a.m_Name == "print") {
                worker.fail_nonthrowing(
                    worker_source, "E0801",
                    "@runtime::print attaches to fn declarations in shipped std", a.m_Span);
                break;
            }
        }
    }
    if (!worker.aborted() && !orig.m_TargetFeatures.empty()) {
        worker.recover_nonthrowing(worker_source,
                                   [&] { worker.target_feature_declaration(orig); });
    }
    if (!worker.aborted() && orig.m_Bench && !orig.m_Poisoned) {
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
        if (r.m_Fn == draft.get()) {
            r.m_Fn = &orig;
        }
    }
    for (auto& r : worker.fn_static_assert_reqs) {
        if (r.m_Fn == draft.get()) {
            r.m_Fn = &orig;
        }
    }
    for (auto& e : worker.generic_call_edges) {
        if (e.m_Caller == draft.get()) {
            e.m_Caller = &orig;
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
    if (!orig.m_Generics.empty() && !program.m_Navigating) {
        value_requirements.record(program, unit, orig,
                                  std::span(generic_call_edges).subspan(first_edge));
    }
    for (auto& v : out.void_calls_out) {
        void_calls.push_back(std::move(v));
    }
    for (auto& h : out.self_hits) {
        default_self_equated_hits.push_back(std::move(h));
    }
    if (commit_summary && out.plain && program.m_BodySummaries) {
        auto* summaries = program.m_BodySummaries;
        if (summaries->m_Current < summaries->m_Tainted.size()) {
            const size_t report_delta = out.diag_count + out.warn_count;
            const bool committed =
                out.non_replayable_effects == 0 && report_delta == 0 && out.checked &&
                !out.capture_failed && !out.stopped && [&] {
                    summaries->m_PendingEffects = std::move(br.effects);
                    return summaries->CommitPendingEffects(summaries->m_Current);
                }();
            if (!committed) {
                summaries->m_PendingEffects.clear();
                summaries->m_Tainted[summaries->m_Current] = 1;
                if (summaries->m_Trace) {
                    auto effects = out.active_effects;
                    if (report_delta != 0) {
                        effects.Add(SummaryEffect::Diagnostic);
                    }
                    if (!effects.m_Kinds.any()) {
                        effects.Add(SummaryEffect::Registry);
                    }
                    summaries->m_Observations[summaries->m_Current].Record(orig, effects);
                }
            }
        }
        program.m_BodyEffects += out.non_replayable_effects;
    }
}
void Checker::annotation_value_text(const const_eval::Value& v, const Type& type,
                                  const Program& program, std::ostringstream& out) {
    if (type.m_Form == Type::Form::Named) {
        if (type.m_Name == "bool") {
            out << (v.bits != 0 ? "b1" : "b0");
            return;
        }
        if (type.Character()) {
            out << 'c' << static_cast<uint32_t>(v.bits);
            return;
        }
        if (type.Integer()) {
            out << 'i' << type.m_Name << ':' << WideDecimal(v.bits);
            return;
        }
        if (type.Floating()) {
            out << 'f' << type.m_Name << ':' << FloatingBits(const_eval::float_value(v.bits));
            return;
        }
        if (type.StringView()) {
            const std::string& sv = v.text ? *v.text : std::string();
            out << 't' << sv.size() << ':' << sv;
            return;
        }
        if (program.m_Enumerations->contains(type.m_Name)) {
            out << 'e' << type.m_Name << ':' << WideDecimal(v.bits);
            return;
        }
        if (const auto st = program.m_Structures->find(type.m_Name);
            st != program.m_Structures->end()) {
            const Structure& structure = *st->second;
            out << 's' << type.m_Name << '{';
            for (size_t i = 0; i < structure.m_Fields.size() && i < v.parts.size(); ++i) {
                if (i > 0) {
                    out << ',';
                }
                out << structure.m_Fields[i].m_Name << '=';
                annotation_value_text(v.parts[i], structure.m_Fields[i].m_Type, program, out);
            }
            out << '}';
            return;
        }
    }
    if (type.m_Form == Type::Form::Array && type.m_Element) {
        out << 'a' << type.m_Length << '[';
        for (size_t i = 0; i < v.parts.size(); ++i) {
            if (i > 0) {
                out << ',';
            }
            annotation_value_text(v.parts[i], *type.m_Element, program, out);
        }
        out << ']';
    }
}
void Checker::annotation_display_text(const const_eval::Value& v, const Type& type,
                                    const Program& program, std::ostringstream& out) {
    if (type.m_Form == Type::Form::Named) {
        if (type.m_Name == "bool") {
            out << (v.bits != 0 ? "true" : "false");
            return;
        }
        if (type.Character()) {
            const uint32_t ch = static_cast<uint32_t>(v.bits);
            if (ch >= 0x20 && ch < 0x7f && ch != '\'' && ch != '\\') {
                out << '\'' << static_cast<char>(ch) << '\'';
            } else {
                out << "'\\u{" << std::hex << ch << std::dec << "}'";
            }
            return;
        }
        if (type.Integer()) {
            out << WideDecimal(v.bits);
            return;
        }
        if (type.Floating()) {
            out << const_eval::float_value(v.bits);
            return;
        }
        if (type.StringView()) {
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
        if (const auto en = program.m_Enumerations->find(type.m_Name);
            en != program.m_Enumerations->end()) {
            out << Agni::DisplayType(type);
            const auto& variants = en->second->m_Variants;
            if (v.bits >= 0 && v.bits < static_cast<Wide>(variants.size())) {
                out << '.' << variants[static_cast<size_t>(v.bits)].m_Name;
            }
            return;
        }
        if (const auto st = program.m_Structures->find(type.m_Name);
            st != program.m_Structures->end()) {
            const Structure& structure = *st->second;
            out << Agni::DisplayType(type) << " {";
            for (size_t i = 0; i < structure.m_Fields.size() && i < v.parts.size(); ++i) {
                out << (i == 0 ? " " : ", ") << structure.m_Fields[i].m_Name << ": ";
                annotation_display_text(v.parts[i], structure.m_Fields[i].m_Type, program, out);
            }
            out << (v.parts.empty() ? "}" : " }");
            return;
        }
    }
    if (type.m_Form == Type::Form::Array && type.m_Element) {
        out << '[';
        for (size_t i = 0; i < v.parts.size(); ++i) {
            if (i > 0) {
                out << ", ";
            }
            annotation_display_text(v.parts[i], *type.m_Element, program, out);
        }
        out << ']';
    }
}
void Checker::body(Function& f) {
    const DeprecatedSuppressGuard dep_guard(FindDeprecation(f.m_Annotations).has_value());
    const void* owner_decl = nullptr;
    if (f.m_MethodType && f.m_MethodType->m_Form == Type::Form::Named) {
        if (auto st = program.m_Structures->find(f.m_MethodType->m_Name);
            st != program.m_Structures->end()) {
            owner_decl = st->second->m_InstanceOf ? st->second->m_InstanceOf : st->second;
        } else if (auto en = program.m_Enumerations->find(f.m_MethodType->m_Name);
                   en != program.m_Enumerations->end()) {
            owner_decl = en->second->m_InstanceOf ? en->second->m_InstanceOf : en->second;
        }
    }
    const DeprecatedOwnerGuard owner_guard(owner_decl);
    // R4d d3: a capturing closure's body checks only after its literal rewrote it (the
    // enclosing body runs first); a literal that never checked has reported its error.
    if (f.m_Closure && !f.m_ClosureRewritten) {
        if (!f.m_ClosureScanned) {
            std::vector<std::string> rebound;
            f.m_ClosureScanned = true;
            ScanClosure(f, rebound, [&](const std::string& inner) {
                return capturing_closure(inner, f.m_Span);
            });
        }
        if (!f.m_ClosureCaptures.empty()) {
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
    result = f.m_Result;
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
                    canonical_current_fn(&f)->m_DefaultBodyTemplate
                        ? default_interface_self_params(unit, *canonical_current_fn(&f))
                        : std::unordered_set<std::string>{});
    if (f.m_AsyncFunction && !f.m_AsyncOp &&
        !(f.m_Closure && (f.m_InferClosureResult ||
                        (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty())))) {
        async_signature(f);
        if (aborted()) {
            scopes.Pop();
            return;
        }
    }
    // An unsafe fn body is not an unsafe block (D556); the caller's depth comes back after.
    const DepthRestore depth(unsafe_depth, 0);
    for (auto& p : f.m_Parameters) {
        p.m_Symbol = symbols_.Bind(p.m_Name, p.m_Type, p.m_MutableBinding, p.m_Span);
    }
    const auto first_edge = generic_call_edges.size();
    bool returns = statement(*f.m_Body, false);
    if (aborted()) {
        scopes.Pop();
        return;
    }
    if (f.m_AsyncFunction && f.m_Closure && !f.m_AsyncOp) {
        if (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty()) {
            f.m_Result = CanonicalType("void");
        }
        async_signature(f);
        if (aborted()) {
            scopes.Pop();
            return;
        }
    }
    current_function = nullptr;
    if (!f.m_Generics.empty() && !program.m_Navigating && !active_body_ctx) {
        value_requirements.record(program, unit, f,
                                  std::span(generic_call_edges).subspan(first_edge));
    }
    if (f.m_NeverResult && !returns) {
        fail_nonthrowing(
            s, "E0815",
            "a `never` function can reach the end of its body; end every path in a call to "
            "a `never` function or a literal while (true) without break",
            f.m_Span);
        scopes.Pop();
        return;
    }
    if (f.m_Result.m_Name != "void" && !returns) {
        fail_nonthrowing(s, "E0108",
                         "non-void function must return on every path (only a literal while "
                         "(true) without break never completes)",
                         f.m_Span);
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
    for (const auto& c : module.m_Constants) {
        if (c.m_Symbol >= 0 && c.m_Symbol >= symbols_.NextId()) {
            symbols_.SerialCursor() = c.m_Symbol + 1;
        }
        if (c.m_Poisoned) {
            scope[c.m_Name] = {c.m_Type, -1, false, {}, {}, c.m_LinkName, true};
            continue;
        }
        if (c.m_Symbol >= 0) {
            symbols_.RecordConstant(c);
        }
        Binding b;
        b.type = c.m_Type;
        b.id = c.m_Symbol;
        b.mut = false;
        b.link_name = c.m_LinkName;
        if (c.m_Expr && StaticViewLiteral(c)) {
            b.view = &c;
        } else if (c.m_Expr && CompositeConstant(c)) {
            b.composite = &c;
        } else if (c.m_Expr) {
            b.constant = c.m_Expr->m_Constant;
            b.floating_constant = c.m_Expr->m_FloatingConstant;
        }
        scope[c.m_Name] = std::move(b);
    }
    for (const auto& g : module.m_Globals) {
        if (g.m_Poisoned) {
            continue;
        }
        if (g.m_CExtern) {
            recover_nonthrowing(s, [&] { symbols_.BindForeign(g); });
        } else if (g.m_IsStatic) {
            recover_nonthrowing(s, [&] { symbols_.BindStatic(g, g.m_Name, g.m_Span); });
        }
        if (aborted()) {
            return;
        }
    }
    for (const auto& [name, symbol] : unit.m_ImportedSymbols) {
        if (symbol.m_Kind != Unit::ImportedSymbol::Kind::Static) {
            continue;
        }
        for (const auto& g : program.m_Units[symbol.m_Unit]->m_Module.m_Globals) {
            if (g.m_IsStatic && g.m_Name == symbol.m_Name && !g.m_Poisoned) {
                recover_nonthrowing(s, [&] { symbols_.BindStatic(g, name, symbol.m_ImportSpan); });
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
    if (f.m_Builtin && !unit.m_ShippedStd) {
        fail_nonthrowing(s, "E0801", "@runtime::builtin attaches to fn declarations in shipped std",
                         f.m_Span);
        return;
    }
    if (!unit.m_ShippedStd) {
        for (const auto& a : f.m_Annotations) {
            if (a.m_Space == "runtime" && a.m_Name == "print") {
                fail_nonthrowing(s, "E0801",
                                 "@runtime::print attaches to fn declarations in shipped std",
                                 a.m_Span);
                return;
            }
        }
    }
    if (!f.m_TargetFeatures.empty()) {
        recover_nonthrowing(s, [&] { target_feature_declaration(f); });
        if (aborted()) {
            return;
        }
    }
    if (f.m_Bench && !f.m_Poisoned) {
        check_bench_signature(f);
        if (aborted()) {
            return;
        }
    }
    if (f.m_Poisoned || f.m_PartialBody || f.m_CAbi == Function::CAbi::Extern || f.m_Builtin) {
        return;
    }
    if (unit.m_ShippedStd && f.m_LazyBody.m_End != 0) {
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
        if (program.m_BodySummaries) {
            if (const auto entered =
                    program.m_BodySummaries->EnterUnit(program, index, ParseLazyBody);
                !entered) {  // P2 b4
                program.m_BodySummaries->m_Stale = true;
                return false;
            }
        }
        return true;
    };
    program.m_CheckingPhase = Program::k_PhaseBodies;
    check_scope.PrepareBodies();
    program.m_NominalContainsArray = std::make_unique<StringUnorderedMap<bool>>();
    if (program.m_Structures && program.m_Enumerations) {
        program.m_NominalContainsArray->reserve(program.m_Structures->size() +
                                                program.m_Enumerations->size());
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
            : owner_(owner), summaries(owner.m_BodySummaries), checkers(ch) {}
        ReplaySession(const ReplaySession&) = delete;
        ReplaySession& operator=(const ReplaySession&) = delete;
        ~ReplaySession() {
            if (summaries) {
                summaries->m_ReplayEffect = nullptr;
            }
        }

        bool Apply(const RecordedEffect& fx) {
            const size_t unit_idx = summaries->m_Current;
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
                        call->callee, std::move(call->args), call->use, call->callee->m_Span);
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
                auto& owner = *owner_.m_Units[op->owner];
                EnsureAsyncOperation(owner_, owner, *owner.m_Source, *op->target);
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
    if (auto* summaries = program.m_BodySummaries) {
        session.replay.emplace(program, summaries->m_ReplayedInstanceCalls,
                               summaries->m_ReplayedFnInstanceCalls);
        summaries->m_ReplayEffect = [&session](const RecordedEffect& fx) {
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
    const bool eligible = !program.m_Navigating && !any_focused && !program.m_Resolutions &&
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
            const ScopedUnitVisit visiting(program, program.m_Units[index].get());
            auto& unit = *program.m_Units[index];
            const PassStep step(progress, unit.m_Module.m_Name);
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
        std::vector<UnitPrefixCapture> prefix_captures(program.m_Units.size());
        const auto batches = PlanBodyBatches(program, order);

        int32_t initial_base_symbol = 1 << 16;
        for (const auto& batch : batches) {
            if (batch.empty()) {
                continue;
            }
            bool any_prefix_stopped = false;
            for (size_t index : batch) {
                const ScopedUnitVisit visiting(program, program.m_Units[index].get());
                auto& unit = *program.m_Units[index];
                const PassStep step(progress, unit.m_Module.m_Name);
                const size_t diag_start = unit.m_Source->m_Diagnostics.size();
                const size_t warn_start = unit.m_Source->m_Warnings.size();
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
                prefix_captures[index].Detach(*unit.m_Source, diag_start, warn_start);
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
                auto& u = *program.m_Units[key.unit_index];
                return key.is_synthesized ? *u.m_Module.m_SynthesizedMethods[key.decl_index]
                                          : u.m_Module.m_Functions[key.decl_index];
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
            std::vector<std::vector<size_t>> unit_slots(program.m_Units.size());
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
                                auto& u = *program.m_Units[ui];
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
                const ScopedUnitVisit visiting(program, program.m_Units[index].get());
                auto& unit = *program.m_Units[index];
                if (program.m_BodySummaries) {
                    program.m_BodySummaries->m_Current = index;
                }
                const size_t unit_diag_start = unit.m_Source->m_Diagnostics.size();
                prefix_captures[index].Restore(*unit.m_Source);
                AdoptFailures(*unit.m_Source, unit_diag_start);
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
                        if (!fn.m_ConstFn && !fn.m_Closure &&
                            (!keys[slot].is_synthesized || fn.m_DefaultBodyTemplate)) {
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
                    const size_t d0 = unit.m_Source->m_Diagnostics.size();
                    for (auto& d : br.diagnostics) {
                        unit.m_Source->m_Diagnostics.push_back(std::move(d));
                    }
                    for (auto& w : br.warnings) {
                        unit.m_Source->m_Warnings.push_back(std::move(w));
                    }
                    AdoptFailures(*unit.m_Source, d0);
                    checkers[index]->commit_worker_outcome(fn, out, br, true);
                    if (out.stopped) {
                        recovery.Stop(SemaBailKind::Stop);
                        return {};
                    }
                    if (const size_t limit = ErrorLimit();
                        limit != 0 && unit.m_Source->m_Diagnostics.size() >= limit) {
                        if (unit.m_Source->m_Diagnostics.back().m_Code != "E0002") {
                            FailNonThrowing(*unit.m_Source, "E0002", ErrorLimitNote(limit),
                                            unit.m_Source->m_Diagnostics.back().m_Span);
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
            program.m_Units[index].get(),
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
