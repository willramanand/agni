#include "lint/StatementChecks.hpp"

#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lint/IntegerBounds.hpp"
#include "lint/LocalUses.hpp"
#include "lint/SourceIndex.hpp"
#include "lint/UnitRules.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/ReturnMove.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/receiver_view.h"
#include "source/SourceFile.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni {
namespace {

void emit_lint(const Source& source, std::vector<Diagnostic>& out, std::string code,
               std::string message, Span span, std::optional<std::string> fix = std::nullopt) {
    Diagnostic d;
    d.m_Code = std::move(code);
    d.m_Message = std::move(message);
    d.m_Span = span;
    d.m_Location = source.Locate(d.m_Span);
    d.m_Fix = std::move(fix);
    out.push_back(std::move(d));
}

// Only a resolved literal variant has a known raw value. An open C enum
// variable can contain a value outside the set of declared discriminants.
bool literal_repr_fits(const Program& program, const Expr& e, const Type& dst) {
    if (e.kind != Expr::PointerMethod || e.text != "distinct_repr" || e.args.size() != 1) {
        return false;
    }
    const auto& v = *e.args.front();
    // Open C enumerators lower to a resolved representation round trip.
    if (v.kind == Expr::PointerMethod && v.text == "distinct_repr" && v.args.size() == 1 &&
        v.args.front()->constant && v.args.front()->type == e.type) {
        return integer_fits(*v.args.front()->constant, dst.bits(), dst.signed_int());
    }
    if (v.kind != Expr::Variant || v.symbol < 0 || v.type.form != Type::Named ||
        !program.enumerations) {
        return false;
    }
    const auto it = program.enumerations->find(v.type.name);
    const auto ordinal = static_cast<size_t>(v.symbol);
    if (it == program.enumerations->end() || !it->second->repr_type ||
        ordinal >= it->second->variants.size()) {
        return false;
    }
    const auto& choice = it->second->variants[ordinal];
    return integer_fits(choice.has_discriminant ? choice.discriminant_value : Wide{ordinal},
                        dst.bits(), dst.signed_int());
}

bool builtin_failure(const Expr* expr) {
    // The checker rewrites only the built-in assert. A user function called
    // assert, a debug-only check or an arbitrary predicate may return normally.
    return expr && expr->kind == Expr::PointerMethod && expr->text == "assert" &&
           !expr->args.empty() && expr->args[0]->kind == Expr::Boolean &&
           expr->args[0]->text == "false";
}

// A straight-line reporting helper may print diagnostics before failing.
// Do not infer termination by name, through indirect calls, or past any
// expression that could return from the enclosing function.
bool reporting_expression(const Expr& e) {
    if (!e.arms.empty() || e.kind == Expr::Try || e.count) {
        return false;
    }
    return std::all_of(e.args.begin(), e.args.end(),
                       [](const auto& arg) { return arg && reporting_expression(*arg); });
}

bool assertion_failure(const Program& program, const Unit& unit, LintTargets& targets,
                       const std::vector<Span>& merged_inactive, const Expr* expr) {
    if (!expr || builtin_failure(expr)) {
        return expr != nullptr;
    }
    const auto* target = targets.find(program, *expr);
    if (!target || target->owner != &unit || target->function->async_function) {
        return false;
    }
    const auto* body = target->function->body.get();
    if (!body || body->kind != Stmt::Block || body->statements.empty()) {
        return false;
    }
    const auto& last = body->statements.back();
    if (last->kind != Stmt::Expression || !builtin_failure(last->expr.get()) ||
        span_is_inactive(merged_inactive, last->span)) {
        return false;
    }
    return std::all_of(body->statements.begin(), body->statements.end() - 1, [](const auto& stmt) {
        return (stmt->kind == Stmt::Discard || stmt->kind == Stmt::Expression) && stmt->expr &&
               reporting_expression(*stmt->expr);
    });
}

bool bound_value(const Expr* e, int symbol) {
    return e && e->kind == Expr::Name && symbol >= 0 && e->symbol == symbol;
}

bool plain_arm(const MatchArm& arm) {
    return !arm.wildcard && !arm.guard && arm.alternatives.empty() && !arm.or_group &&
           arm.target_conditions.empty() && arm.field_tests.empty();
}

bool projects_result(const Expr& e) {
    // An explicit two-arm success test or conversion to an optional uses the
    // discriminant. A default scalar or identical arms can still hide failure.
    if (e.arms.size() != 2 || !e.arms[0] || !e.arms[1] || !plain_arm(*e.arms[0]) ||
        !plain_arm(*e.arms[1])) {
        return false;
    }
    const MatchArm* success = e.arms[0].get();
    const MatchArm* failure = e.arms[1].get();
    if (success->variant == ".err" || success->variant == "err") {
        std::swap(success, failure);
    }
    if ((success->variant != ".ok" && success->variant != "ok") ||
        (failure->variant != ".err" && failure->variant != "err") || !success->expr ||
        !failure->expr) {
        return false;
    }
    const auto& yes = *success->expr;
    const auto& no = *failure->expr;
    if (yes.kind == Expr::Boolean && no.kind == Expr::Boolean) {
        return yes.text != no.text;
    }
    return e.type.form == Type::Optional && no.kind == Expr::Null &&
           (yes.kind == Expr::Present ||
            (success->symbols.size() == 1 && bound_value(&yes, success->symbols.front()) &&
             yes.type.form != Type::Optional));
}

bool has_arm_rationale(const Source& source, Span span) {
    // Accept prose attached directly to the error arm, regardless of which
    // verbs the author uses. Ignore headings, work markers and directives.
    const std::string_view text = source.m_Text;
    if (span.m_Start >= text.size()) {
        return false;
    }
    size_t pos = line_start_of(text, span.m_Start);
    if (!line_is_blank(text.substr(pos, span.m_Start - pos))) {
        return false;
    }
    size_t words = 0;
    bool sentence = false;
    while (pos > 0) {
        const size_t start = line_start_of(text, pos - 1);
        auto line = strip_space(text.substr(start, pos - 1 - start));
        if (!line.starts_with("//") || line.starts_with("///") || is_lint_directive(line)) {
            break;
        }
        line = strip_space(line.substr(2));
        const auto lower = to_lower_ascii(line);
        if (line.empty() || lower.find("todo") != std::string::npos ||
            lower.find("fixme") != std::string::npos || lower.find("xxx") != std::string::npos) {
            return false;
        }
        sentence = sentence || line.ends_with('.') || line.ends_with('!') || line.ends_with(')');
        bool in_word = false;
        for (const char c : line) {
            const bool word = word_byte(c);
            words += word && !in_word;
            in_word = word;
        }
        pos = start;
    }
    return sentence && words >= 4;
}

bool rv_entry_covered_by(const ReceiverView& view, const ReceiverViewEntry& entry) {
    for (const auto& allow : view.entries) {
        if (allow.field_indices.size() <= entry.field_indices.size() &&
            std::equal(allow.field_indices.begin(), allow.field_indices.end(),
                       entry.field_indices.begin()) &&
            (allow.exclusive || !entry.exclusive)) {
            return true;
        }
    }
    return false;
}

} // namespace

void check_counting_for(const Source& source, const Stmt& st, std::vector<Diagnostic>& out) {
    const auto* init = st.init.get();
    const auto* cond = st.condition.get();
    const auto* step = st.increment.get();
    if (!init || !cond || !step || !st.body || init->kind != Stmt::Binding ||
        !init->mutable_binding || !init->expr || cond->kind != Expr::Binary ||
        (cond->text != "<" && cond->text != "<=") || cond->args.size() != 2 ||
        step->kind != Stmt::Assign || !step->place || !step->expr) {
        return;
    }
    const auto& name = init->name;
    const auto one = [](const Expr& e) {
        return e.kind == Expr::Integer && e.literal == Expr::Literal::Number && e.text == "1";
    };
    const auto named = [&](const Expr& e) { return e.kind == Expr::Name && e.text == name; };
    // `i += 1` (the checker makes its value `<place> + 1`) or `i = i + 1`.
    const auto& value = *step->expr;
    const bool plus_one = value.kind == Expr::Binary && value.text == "+" &&
                          value.args.size() == 2 && one(*value.args[1]);
    const bool steps_one = step->op == "+="  ? one(value) || plus_one
                           : step->op == "=" ? plus_one && named(*value.args[0])
                                             : false;
    if (name.StartsWith('$') || !named(*cond->args[0]) || !named(*step->place) || !steps_one) {
        return;
    }
    const auto& start = *init->expr;
    const auto& stop = *cond->args[1];
    const auto start_root = simple_bound(start);
    const auto stop_root = simple_bound(stop);
    if (!start_root || !stop_root) {
        return;
    }
    // D-C264: the range counts in the non-literal bound's type (both literal = i32), so
    // the rewrite keeps `i`'s type only when every non-literal bound already has it.
    const auto& type = init->type;
    if (!type.integer()) {
        return;
    }
    const bool start_literal = start_root->empty(), stop_literal = stop_root->empty();
    if (start_literal && stop_literal ? !(type == Type{"i32"})
                                      : (!start_literal && !(start.type == type)) ||
                                            (!stop_literal && !(stop.type == type))) {
        return;
    }
    Touched touched;
    touched.stmt(st.body.get());
    if (touched.has(name) || (!stop_literal && touched.has(*stop_root))) {
        return;
    }
    // A bound read through a mutable reference / pointer can change inside any call that
    // is handed the same reference (`bump(p)` with `p.n`), which the names above miss.
    if (!stop_literal) {
        const auto* root = bound_root(stop);
        if (!root) {
            return;
        }
        const auto& root_type = root->type;
        if (root_type.pointer() ||
            (touched.calls && (root_type.contains_mutable_borrow() || root_type.contains_ref_struct()))) {
            return;
        }
    }
    // The head's parentheses: `(` after `for` (a label comes before it), `)` before the body.
    const auto open = source.m_Text.find('(', st.span.m_Start);
    const auto body = st.body->span.m_Start;
    if (open == std::string::npos || body > source.m_Text.size() || open >= body) {
        return;
    }
    auto close = source.m_Text.rfind(')', body);
    if (close == std::string::npos || close <= open) {
        return;
    }
    const auto first = text_of(source, start.span), last = text_of(source, stop.span);
    if (first.empty() || last.empty()) {
        return;
    }
    std::string fix = "(";
    fix.append(name).append(" in ").append(first);
    fix.append(cond->text == "<=" ? "..=" : "..").append(last).append(")");
    emit_lint(source, out, "W0920", "counting `for` loop: write `for " + fix + "`",
              {open, close + 1}, fix);
}

void check_lossy_cast_expr(const Program& program, const Source& source, const SourceIndex& index,
                           const IntegerGuards& integer_guards, const Expr& e,
                           std::vector<Diagnostic>& out) {
    if (e.redundant_cast || e.dyn_interface != nullptr || e.args.size() != 1) {
        return;
    }
    const auto whole = text_of(source, e.span);
    if (whole.empty() || !contains_as_keyword(whole)) {
        return;
    }
    const Type& src = e.args[0]->type;
    const Type& dst = e.type;
    if (src.form == Type::Parameter || dst.form == Type::Parameter) {
        return;
    }
    if ((src.bits() == 0 && !src.pointer()) || (dst.bits() == 0 && !dst.pointer())) {
        return;
    }
    if (dst.integer() &&
        (expr_fits_integer(*e.args[0], dst.bits(), dst.signed_int()) ||
         integer_guards.fits(*e.args[0], dst) || literal_repr_fits(program, *e.args[0], dst))) {
        return;
    }
    std::string reason;
    if (src.integer() && dst.integer()) {
        const bool lossless =
            (src.signed_int() == dst.signed_int() && dst.bits() >= src.bits()) ||
            (!src.signed_int() && dst.signed_int() && dst.bits() > src.bits());
        if (lossless) {
            return;
        }
        if (dst.bits() < src.bits() && src.signed_int() != dst.signed_int()) {
            reason = "narrowing and sign-changing";
        } else if (dst.bits() < src.bits()) {
            reason = "narrowing";
        } else {
            reason = "sign-changing";
        }
    } else if (src.floating() && dst.integer()) {
        reason = "truncating float-to-integer";
    } else if (src.floating() && dst.floating() && dst.bits() < src.bits()) {
        reason = "narrowing float";
    } else if ((src.pointer() && dst.integer()) || (src.integer() && dst.pointer())) {
        reason = "pointer/integer";
    } else {
        return;
    }
    static constexpr std::initializer_list<std::string_view> kCastWords = {
        "truncat",    "wrap",  "lossy", "narrow",  "sign",   "clamped", "clamp", "bounded",
        "bounds",     "range", "fits",  "checked", "safe",   "safety",  "bit",   "reinterp",
        "provenance", "ffi",   "abi",   "c_int",   "c_size", "syscall", "win32", "posix",
    };
    if (has_intentional_comment(source, index, e.span, "W0925", "lossy_cast", kCastWords)) {
        return;
    }
    emit_lint(source, out, "W0925",
              reason + " cast `" + display_diagnostic_type(program, src) + " as " +
                  display_diagnostic_type(program, dst) + "`",
              e.span);
}

void check_discarded_error_expr(const Program& program, const Unit& unit, const Source& source,
                                const SourceIndex& index, LintTargets& targets, UnitRules& rules,
                                const std::vector<Span>& merged_inactive,
                                const LocalUses& used_symbols, const Expr& e, Span statement) {
    if (e.args.empty()) {
        return;
    }
    Type scrut = e.args[0]->type;
    if (scrut.reference() && scrut.element) {
        scrut = *scrut.element;
    }
    if (scrut.form != Type::Result || !scrut.error || scrut.error->name == "void" ||
        projects_result(e)) {
        return;
    }
    static constexpr std::initializer_list<std::string_view> kDiscardErrWords = {
        "ignore",    "ignored",  "discard",  "best-effort", "best effort", "ok to fail",
        "non-fatal", "nonfatal", "fallback", "harmless",    "benign",      "suppress",
        "swallow",   "silent",   "shutdown", "cleanup",     "teardown",
    };
    const auto stmt_diverges = [&](auto& self, const Stmt* st) -> bool {
        if (!st) {
            return false;
        }
        switch (st->kind) {
        case Stmt::Return:
        case Stmt::Break:
        case Stmt::Continue:
            return true;
        case Stmt::Expression:
        case Stmt::Match:
            return st->expr && (st->expr->terminates ||
                                assertion_failure(program, unit, targets, merged_inactive,
                                                  st->expr.get()));
        case Stmt::Block:
            for (const auto& sub : st->statements) {
                if (self(self, sub.get())) {
                    return true;
                }
            }
            return false;
        case Stmt::If:
        case Stmt::IfLet:
            return self(self, st->body.get()) && self(self, st->otherwise.get());
        default:
            return false;
        }
    };
    const auto arm_diverges_or_returns_err = [&](const MatchArm& arm) -> bool {
        if (arm.terminates) {
            return true;
        }
        if (arm.expr) {
            if (arm.expr->terminates ||
                assertion_failure(program, unit, targets, merged_inactive, arm.expr.get())) {
                return true;
            }
            if (arm.expr->kind == Expr::Variant && arm.expr->result_constructor &&
                (arm.expr->text == ".err" || arm.expr->text == "err")) {
                return true;
            }
        }
        return stmt_diverges(stmt_diverges, arm.body.get());
    };
    for (const auto& arm : e.arms) {
        if (!arm || !arm->positional || (arm->variant != ".err" && arm->variant != "err")) {
            continue;
        }
        bool discarded = false;
        if (!arm->payload_patterns.empty() && arm->payload_patterns[0] &&
            arm->payload_patterns[0]->kind == MatchPattern::Kind::Wildcard) {
            discarded = true;
        } else if (arm->payload_patterns.empty() && arm->bindings.size() == 1) {
            const auto& b = arm->bindings[0];
            if (b == "_" || (b.size() > 1 && b[0] == '_' && arm->symbols.size() == 1 &&
                             arm->symbols[0] >= 0 && !used_symbols.contains(arm->symbols[0]))) {
                discarded = true;
            }
        }
        if (!discarded || arm_diverges_or_returns_err(*arm)) {
            continue;
        }
        if (has_arm_rationale(source, arm->span) ||
            has_intentional_comment(source, index, arm->span, "W0928", "discarded_error",
                                    kDiscardErrWords, {}, CommentScope::Arm) ||
            has_intentional_comment(source, index, e.span, "W0928", "discarded_error",
                                    kDiscardErrWords, {}, CommentScope::Outer)) {
            continue;
        }
        Diagnostic d;
        d.m_Span = arm->span;
        d.m_Message = "discarded error payload of type `" +
                    display_diagnostic_type(program, *scrut.error) +
                    "` without comment explaining why failure is safe to ignore";
        rules.report(std::move(d), diagnostic_rules::unexplained_error_discard,
                     rules.error_discard, arm->span, statement);
    }
}

void check_needless_discard_stmt(const Program& program, const Source& source,
                                 const SourceIndex& index, UnitRules& rules,
                                 const std::vector<Span>& merged_inactive,
                                 Function* generic_function,
                                 std::optional<borrow_results::Storage>& result_storage,
                                 Span current_fn_span, const Stmt& st) {
    if (st.destructure_end || !st.expr || span_is_inactive(merged_inactive, st.span)) {
        return;
    }
    const auto whole = text_of(source, st.span);
    if (!whole.starts_with("discard") || (whole.size() > 7 && word_byte(whole[7]))) {
        return;
    }
    const Type& type = st.expr->type;
    if (type.name.empty() || type.contains_linear()) {
        return;
    }
    // Deleting discard can impose a result-free requirement on callers.
    // Query the same storage as borrowing, including associated types, without
    // publishing any obligations. Phantom arguments carry no such duty.
    if (generic_function && !result_storage) {
        result_storage.emplace(program, *generic_function, true, [](uint64_t) {});
    }
    if (result_storage ? result_storage->may_store_result(type) : type.contains_result()) {
        return;
    }
    // Explicit early destruction (`discard move x`) and borrow/view termination
    // (`discard r`) are intentional lifetime boundaries rather than ignored results.
    if (st.expr->kind == Expr::Move && (!type.copyable() || type.needs_cleanup())) {
        return;
    }
    if (st.expr->kind == Expr::Name && (type.reference() || type.contains_borrow())) {
        return;
    }
    static constexpr std::initializer_list<std::string_view> kNeedlessDiscardWords = {
        "ignore", "ignored", "silent", "suppress", "keep", "placeholder", "todo", "fixme",
    };
    if (permits_prose(rules.discard) &&
        (has_intentional_comment(source, index, st.span, "W0938", "needless_discard",
                                 kNeedlessDiscardWords) ||
         has_intentional_comment(source, index, st.span, "W0928", "needless_discard",
                                 kNeedlessDiscardWords))) {
        return;
    }
    const std::string_view text = source.m_Text;
    size_t remove_end = st.span.m_Start + 7;
    while (remove_end < st.expr->span.m_Start && remove_end < text.size() &&
           (text[remove_end] == ' ' || text[remove_end] == '\t' || text[remove_end] == '\r' ||
            text[remove_end] == '\n')) {
        ++remove_end;
    }
    const auto starts_with_kw = [&](std::string_view kw) {
        if (remove_end + kw.size() > text.size()) {
            return false;
        }
        const auto tail = text.substr(remove_end);
        return tail.starts_with(kw) && (tail.size() == kw.size() || !word_byte(tail[kw.size()]));
    };
    // `discard if (...) { v } else { w };` places `if` in expression position, where
    // dropping `discard` changes grammar to statement-form `if` and breaks tail values.
    if (starts_with_kw("if") || starts_with_kw("match")) {
        return;
    }
    std::optional<std::string> fix;
    Span span = {st.span.m_Start, st.span.m_Start + 7};
    if (remove_end == st.expr->span.m_Start) {
        span = {st.span.m_Start, remove_end};
        fix = std::string{};
    }
    std::string msg = type.name == "void"
                          ? "needless `discard` on `void` expression; drop `discard`"
                          : "needless `discard` on non-result value of type `" +
                                display_diagnostic_type(program, type) + "`; drop `discard`";
    Diagnostic d;
    d.m_Message = std::move(msg);
    d.m_Span = span;
    d.m_Fix = std::move(fix);
    rules.report(std::move(d), diagnostic_rules::needless_discard, rules.discard, st.span,
                 current_fn_span);
}

void check_redundant_return_move_expr(const Source& source, const SourceIndex& index,
                                      UnitRules& rules, const std::vector<Span>& merged_inactive,
                                      Span current_fn_span, const E& root_expr, Span statement) {
    visit_return_move_targets(root_expr, [&](const E& e) {
        if (!e || span_is_inactive(merged_inactive, e->span)) {
            return;
        }
        if (e->kind != Expr::Move || e->args.size() != 1 || !e->args[0]) {
            return;
        }
        const Expr& inner = *e->args[0];
        if (e->span.m_Start >= inner.span.m_Start || e->span.m_End > source.m_Text.size()) {
            return;
        }
        const auto whole = text_of(source, e->span);
        if (!whole.starts_with("move") || (whole.size() > 4 && word_byte(whole[4]))) {
            return;
        }
        if (!inner.is_place || inner.type.copyable() || !return_move_place(inner)) {
            return;
        }
        const Expr* root = &inner;
        while (root->kind == Expr::Member && !root->args.empty() && root->args[0]) {
            root = root->args[0].get();
        }
        if (root->text.empty() || root->text[0] == '$') {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kRedundantMoveWords = {
            "explicit",
            "keep",
        };
        if (permits_prose(rules.move) &&
            has_intentional_comment(source, index, e->span, "W0939", "redundant_return_move",
                                    kRedundantMoveWords)) {
            return;
        }
        const std::string_view text = source.m_Text;
        size_t remove_end = e->span.m_Start + 4;
        while (remove_end < inner.span.m_Start && remove_end < text.size() &&
               (text[remove_end] == ' ' || text[remove_end] == '\t' || text[remove_end] == '\r' ||
                text[remove_end] == '\n')) {
            ++remove_end;
        }
        std::optional<std::string> fix;
        Span span = {e->span.m_Start, e->span.m_Start + 4};
        if (remove_end == inner.span.m_Start) {
            span = {e->span.m_Start, remove_end};
            fix = std::string{};
        }
        Diagnostic d;
        d.m_Message =
            "redundant `move` in return position; the compiler moves this returned value "
            "automatically";
        d.m_Span = span;
        d.m_Fix = std::move(fix);
        rules.report(std::move(d), diagnostic_rules::redundant_return_move, rules.move, statement,
                     current_fn_span);
    });
}

void check_receiver_view_fn(const Program& program, const Source& source, const SourceIndex& index,
                            const Function& f, std::vector<Diagnostic>& out) {
    if (!f.public_symbol || !f.receiver_view_written || !f.exported_receiver_view.active ||
        !f.inferred_receiver_view.active ||
        f.receiver_view_span.m_End <= f.receiver_view_span.m_Start) {
        return;
    }
    // Only suggest narrowing when the body itself respects the written view.
    for (const auto& used : f.inferred_receiver_view.entries) {
        if (!rv_entry_covered_by(f.exported_receiver_view, used)) {
            return;
        }
    }
    bool strictly_wider = false;
    for (const auto& allow : f.exported_receiver_view.entries) {
        if (!rv_entry_covered_by(f.inferred_receiver_view, allow)) {
            strictly_wider = true;
            break;
        }
    }
    if (!strictly_wider) {
        return;
    }
    static constexpr std::initializer_list<std::string_view> kReceiverViewWords = {
        "future", "compat", "reserved", "api", "contract", "interface", "stable", "keep",
    };
    if (has_intentional_comment(source, index, f.receiver_view_span, "W0929", "receiver_view",
                                kReceiverViewWords, f.doc) ||
        has_intentional_comment(source, index, f.span, "W0929", "receiver_view",
                                kReceiverViewWords, f.doc)) {
        return;
    }
    const std::string narrowed = format_receiver_view(program, f, f.inferred_receiver_view);
    if (narrowed.empty()) {
        return;
    }
    emit_lint(source, out, "W0929",
              "receiver view is wider than needed by method body; narrow to `" + narrowed + "`",
              f.receiver_view_span, narrowed);
}

} // namespace Agni
