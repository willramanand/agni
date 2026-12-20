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
#include "sema/ReceiverView.hpp"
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
    if (e.m_Kind != Expr::Kind::PointerMethod || e.m_Text != "distinct_repr" || e.m_Args.size() != 1) {
        return false;
    }
    const auto& v = *e.m_Args.front();
    // Open C enumerators lower to a resolved representation round trip.
    if (v.m_Kind == Expr::Kind::PointerMethod && v.m_Text == "distinct_repr" && v.m_Args.size() == 1 &&
        v.m_Args.front()->m_Constant && v.m_Args.front()->m_Type == e.m_Type) {
        return integer_fits(*v.m_Args.front()->m_Constant, dst.Bits(), dst.SignedInt());
    }
    if (v.m_Kind != Expr::Kind::Variant || v.m_Symbol < 0 || v.m_Type.m_Form != Type::Form::Named ||
        !program.m_Enumerations) {
        return false;
    }
    const auto it = program.m_Enumerations->find(v.m_Type.m_Name);
    const auto ordinal = static_cast<size_t>(v.m_Symbol);
    if (it == program.m_Enumerations->end() || !it->second->m_ReprType ||
        ordinal >= it->second->m_Variants.size()) {
        return false;
    }
    const auto& choice = it->second->m_Variants[ordinal];
    return integer_fits(choice.m_HasDiscriminant ? choice.m_DiscriminantValue : Wide{ordinal},
                        dst.Bits(), dst.SignedInt());
}

bool builtin_failure(const Expr* expr) {
    // The checker rewrites only the built-in assert. A user function called
    // assert, a debug-only check or an arbitrary predicate may return normally.
    return expr && expr->m_Kind == Expr::Kind::PointerMethod && expr->m_Text == "assert" &&
           !expr->m_Args.empty() && expr->m_Args[0]->m_Kind == Expr::Kind::Boolean &&
           expr->m_Args[0]->m_Text == "false";
}

// A straight-line reporting helper may print diagnostics before failing.
// Do not infer termination by name, through indirect calls, or past any
// expression that could return from the enclosing function.
bool reporting_expression(const Expr& e) {
    if (!e.m_Arms.empty() || e.m_Kind == Expr::Kind::Try || e.m_Count) {
        return false;
    }
    return std::all_of(e.m_Args.begin(), e.m_Args.end(),
                       [](const auto& arg) { return arg && reporting_expression(*arg); });
}

bool assertion_failure(const Program& program, const Unit& unit, LintTargets& targets,
                       const std::vector<Span>& merged_inactive, const Expr* expr) {
    if (!expr || builtin_failure(expr)) {
        return expr != nullptr;
    }
    const auto* target = targets.find(program, *expr);
    if (!target || target->owner != &unit || target->function->m_AsyncFunction) {
        return false;
    }
    const auto* body = target->function->m_Body.Get();
    if (!body || body->m_Kind != Stmt::Kind::Block || body->m_Statements.empty()) {
        return false;
    }
    const auto& last = body->m_Statements.back();
    if (last->m_Kind != Stmt::Kind::Expression || !builtin_failure(last->m_Expr.Get()) ||
        span_is_inactive(merged_inactive, last->m_Span)) {
        return false;
    }
    return std::all_of(body->m_Statements.begin(), body->m_Statements.end() - 1, [](const auto& stmt) {
        return (stmt->m_Kind == Stmt::Kind::Discard || stmt->m_Kind == Stmt::Kind::Expression) && stmt->m_Expr &&
               reporting_expression(*stmt->m_Expr);
    });
}

bool bound_value(const Expr* e, int symbol) {
    return e && e->m_Kind == Expr::Kind::Name && symbol >= 0 && e->m_Symbol == symbol;
}

bool plain_arm(const MatchArm& arm) {
    return !arm.m_Wildcard && !arm.m_Guard && arm.m_Alternatives.empty() && !arm.m_OrGroup &&
           arm.m_TargetConditions.empty() && arm.m_FieldTests.empty();
}

bool projects_result(const Expr& e) {
    // An explicit two-arm success test or conversion to an optional uses the
    // discriminant. A default scalar or identical arms can still hide failure.
    if (e.m_Arms.size() != 2 || !e.m_Arms[0] || !e.m_Arms[1] || !plain_arm(*e.m_Arms[0]) ||
        !plain_arm(*e.m_Arms[1])) {
        return false;
    }
    const MatchArm* success = e.m_Arms[0].Get();
    const MatchArm* failure = e.m_Arms[1].Get();
    if (success->m_Variant == ".err" || success->m_Variant == "err") {
        std::swap(success, failure);
    }
    if ((success->m_Variant != ".ok" && success->m_Variant != "ok") ||
        (failure->m_Variant != ".err" && failure->m_Variant != "err") || !success->m_Expr ||
        !failure->m_Expr) {
        return false;
    }
    const auto& yes = *success->m_Expr;
    const auto& no = *failure->m_Expr;
    if (yes.m_Kind == Expr::Kind::Boolean && no.m_Kind == Expr::Kind::Boolean) {
        return yes.m_Text != no.m_Text;
    }
    return e.m_Type.m_Form == Type::Form::Optional && no.m_Kind == Expr::Kind::Null &&
           (yes.m_Kind == Expr::Kind::Present ||
            (success->m_Symbols.size() == 1 && bound_value(&yes, success->m_Symbols.front()) &&
             yes.m_Type.m_Form != Type::Form::Optional));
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
    for (const auto& allow : view.m_Entries) {
        if (allow.m_FieldIndices.size() <= entry.m_FieldIndices.size() &&
            std::equal(allow.m_FieldIndices.begin(), allow.m_FieldIndices.end(),
                       entry.m_FieldIndices.begin()) &&
            (allow.m_Exclusive || !entry.m_Exclusive)) {
            return true;
        }
    }
    return false;
}

} // namespace

void check_counting_for(const Source& source, const Stmt& st, std::vector<Diagnostic>& out) {
    const auto* init = st.m_Init.Get();
    const auto* cond = st.m_Condition.Get();
    const auto* step = st.m_Increment.Get();
    if (!init || !cond || !step || !st.m_Body || init->m_Kind != Stmt::Kind::Binding ||
        !init->m_MutableBinding || !init->m_Expr || cond->m_Kind != Expr::Kind::Binary ||
        (cond->m_Text != "<" && cond->m_Text != "<=") || cond->m_Args.size() != 2 ||
        step->m_Kind != Stmt::Kind::Assign || !step->m_Place || !step->m_Expr) {
        return;
    }
    const auto& name = init->m_Name;
    const auto one = [](const Expr& e) {
        return e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Number && e.m_Text == "1";
    };
    const auto named = [&](const Expr& e) { return e.m_Kind == Expr::Kind::Name && e.m_Text == name; };
    // `i += 1` (the checker makes its value `<place> + 1`) or `i = i + 1`.
    const auto& value = *step->m_Expr;
    const bool plus_one = value.m_Kind == Expr::Kind::Binary && value.m_Text == "+" &&
                          value.m_Args.size() == 2 && one(*value.m_Args[1]);
    const bool steps_one = step->m_Op == "+="  ? one(value) || plus_one
                           : step->m_Op == "=" ? plus_one && named(*value.m_Args[0])
                                             : false;
    if (name.StartsWith('$') || !named(*cond->m_Args[0]) || !named(*step->m_Place) || !steps_one) {
        return;
    }
    const auto& start = *init->m_Expr;
    const auto& stop = *cond->m_Args[1];
    const auto start_root = simple_bound(start);
    const auto stop_root = simple_bound(stop);
    if (!start_root || !stop_root) {
        return;
    }
    // D-C264: the range counts in the non-literal bound's type (both literal = i32), so
    // the rewrite keeps `i`'s type only when every non-literal bound already has it.
    const auto& type = init->m_Type;
    if (!type.Integer()) {
        return;
    }
    const bool start_literal = start_root->empty(), stop_literal = stop_root->empty();
    if (start_literal && stop_literal ? !(type == Type{"i32"})
                                      : (!start_literal && !(start.m_Type == type)) ||
                                            (!stop_literal && !(stop.m_Type == type))) {
        return;
    }
    Touched touched;
    touched.stmt(st.m_Body.Get());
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
        const auto& root_type = root->m_Type;
        if (root_type.Pointer() ||
            (touched.calls && (root_type.ContainsMutableBorrow() || root_type.ContainsRefStruct()))) {
            return;
        }
    }
    // The head's parentheses: `(` after `for` (a label comes before it), `)` before the body.
    const auto open = source.m_Text.find('(', st.m_Span.m_Start);
    const auto body = st.m_Body->m_Span.m_Start;
    if (open == std::string::npos || body > source.m_Text.size() || open >= body) {
        return;
    }
    auto close = source.m_Text.rfind(')', body);
    if (close == std::string::npos || close <= open) {
        return;
    }
    const auto first = text_of(source, start.m_Span), last = text_of(source, stop.m_Span);
    if (first.empty() || last.empty()) {
        return;
    }
    std::string fix = "(";
    fix.append(name).append(" in ").append(first);
    fix.append(cond->m_Text == "<=" ? "..=" : "..").append(last).append(")");
    emit_lint(source, out, "W0920", "counting `for` loop: write `for " + fix + "`",
              {open, close + 1}, fix);
}

void check_lossy_cast_expr(const Program& program, const Source& source, const SourceIndex& index,
                           const IntegerGuards& integer_guards, const Expr& e,
                           std::vector<Diagnostic>& out) {
    if (e.m_RedundantCast || e.m_DynInterface != nullptr || e.m_Args.size() != 1) {
        return;
    }
    const auto whole = text_of(source, e.m_Span);
    if (whole.empty() || !contains_as_keyword(whole)) {
        return;
    }
    const Type& src = e.m_Args[0]->m_Type;
    const Type& dst = e.m_Type;
    if (src.m_Form == Type::Form::Parameter || dst.m_Form == Type::Form::Parameter) {
        return;
    }
    if ((src.Bits() == 0 && !src.Pointer()) || (dst.Bits() == 0 && !dst.Pointer())) {
        return;
    }
    if (dst.Integer() &&
        (expr_fits_integer(*e.m_Args[0], dst.Bits(), dst.SignedInt()) ||
         integer_guards.fits(*e.m_Args[0], dst) || literal_repr_fits(program, *e.m_Args[0], dst))) {
        return;
    }
    std::string reason;
    if (src.Integer() && dst.Integer()) {
        const bool lossless =
            (src.SignedInt() == dst.SignedInt() && dst.Bits() >= src.Bits()) ||
            (!src.SignedInt() && dst.SignedInt() && dst.Bits() > src.Bits());
        if (lossless) {
            return;
        }
        if (dst.Bits() < src.Bits() && src.SignedInt() != dst.SignedInt()) {
            reason = "narrowing and sign-changing";
        } else if (dst.Bits() < src.Bits()) {
            reason = "narrowing";
        } else {
            reason = "sign-changing";
        }
    } else if (src.Floating() && dst.Integer()) {
        reason = "truncating float-to-integer";
    } else if (src.Floating() && dst.Floating() && dst.Bits() < src.Bits()) {
        reason = "narrowing float";
    } else if ((src.Pointer() && dst.Integer()) || (src.Integer() && dst.Pointer())) {
        reason = "pointer/integer";
    } else {
        return;
    }
    static constexpr std::initializer_list<std::string_view> kCastWords = {
        "truncat",    "wrap",  "lossy", "narrow",  "sign",   "clamped", "clamp", "bounded",
        "bounds",     "range", "fits",  "checked", "safe",   "safety",  "bit",   "reinterp",
        "provenance", "ffi",   "abi",   "c_int",   "c_size", "syscall", "win32", "posix",
    };
    if (has_intentional_comment(source, index, e.m_Span, "W0925", "lossy_cast", kCastWords)) {
        return;
    }
    emit_lint(source, out, "W0925",
              reason + " cast `" + DisplayDiagnosticType(program, src) + " as " +
                  DisplayDiagnosticType(program, dst) + "`",
              e.m_Span);
}

void check_discarded_error_expr(const Program& program, const Unit& unit, const Source& source,
                                const SourceIndex& index, LintTargets& targets, UnitRules& rules,
                                const std::vector<Span>& merged_inactive,
                                const LocalUses& used_symbols, const Expr& e, Span statement) {
    if (e.m_Args.empty()) {
        return;
    }
    Type scrut = e.m_Args[0]->m_Type;
    if (scrut.Reference() && scrut.m_Element) {
        scrut = *scrut.m_Element;
    }
    if (scrut.m_Form != Type::Form::Result || !scrut.m_Error || scrut.m_Error->m_Name == "void" ||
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
        switch (st->m_Kind) {
        case Stmt::Kind::Return:
        case Stmt::Kind::Break:
        case Stmt::Kind::Continue:
            return true;
        case Stmt::Kind::Expression:
        case Stmt::Kind::Match:
            return st->m_Expr && (st->m_Expr->m_Terminates ||
                                assertion_failure(program, unit, targets, merged_inactive,
                                                  st->m_Expr.Get()));
        case Stmt::Kind::Block:
            for (const auto& sub : st->m_Statements) {
                if (self(self, sub.Get())) {
                    return true;
                }
            }
            return false;
        case Stmt::Kind::If:
        case Stmt::Kind::IfLet:
            return self(self, st->m_Body.Get()) && self(self, st->m_Otherwise.Get());
        default:
            return false;
        }
    };
    const auto arm_diverges_or_returns_err = [&](const MatchArm& arm) -> bool {
        if (arm.m_Terminates) {
            return true;
        }
        if (arm.m_Expr) {
            if (arm.m_Expr->m_Terminates ||
                assertion_failure(program, unit, targets, merged_inactive, arm.m_Expr.Get())) {
                return true;
            }
            if (arm.m_Expr->m_Kind == Expr::Kind::Variant && arm.m_Expr->m_ResultConstructor &&
                (arm.m_Expr->m_Text == ".err" || arm.m_Expr->m_Text == "err")) {
                return true;
            }
        }
        return stmt_diverges(stmt_diverges, arm.m_Body.Get());
    };
    for (const auto& arm : e.m_Arms) {
        if (!arm || !arm->m_Positional || (arm->m_Variant != ".err" && arm->m_Variant != "err")) {
            continue;
        }
        bool discarded = false;
        if (!arm->m_PayloadPatterns.empty() && arm->m_PayloadPatterns[0] &&
            arm->m_PayloadPatterns[0]->m_Kind == MatchPattern::Kind::Wildcard) {
            discarded = true;
        } else if (arm->m_PayloadPatterns.empty() && arm->m_Bindings.size() == 1) {
            const auto& b = arm->m_Bindings[0];
            if (b == "_" || (b.size() > 1 && b[0] == '_' && arm->m_Symbols.size() == 1 &&
                             arm->m_Symbols[0] >= 0 && !used_symbols.contains(arm->m_Symbols[0]))) {
                discarded = true;
            }
        }
        if (!discarded || arm_diverges_or_returns_err(*arm)) {
            continue;
        }
        if (has_arm_rationale(source, arm->m_Span) ||
            has_intentional_comment(source, index, arm->m_Span, "W0928", "discarded_error",
                                    kDiscardErrWords, {}, CommentScope::Arm) ||
            has_intentional_comment(source, index, e.m_Span, "W0928", "discarded_error",
                                    kDiscardErrWords, {}, CommentScope::Outer)) {
            continue;
        }
        Diagnostic d;
        d.m_Span = arm->m_Span;
        d.m_Message = "discarded error payload of type `" +
                    DisplayDiagnosticType(program, *scrut.m_Error) +
                    "` without comment explaining why failure is safe to ignore";
        rules.report(std::move(d), diagnostic_rules::unexplained_error_discard,
                     rules.error_discard, arm->m_Span, statement);
    }
}

void check_needless_discard_stmt(const Program& program, const Source& source,
                                 const SourceIndex& index, UnitRules& rules,
                                 const std::vector<Span>& merged_inactive,
                                 Function* generic_function,
                                 std::optional<BorrowResults::Storage>& result_storage,
                                 Span current_fn_span, const Stmt& st) {
    if (st.m_DestructureEnd || !st.m_Expr || span_is_inactive(merged_inactive, st.m_Span)) {
        return;
    }
    const auto whole = text_of(source, st.m_Span);
    if (!whole.starts_with("discard") || (whole.size() > 7 && word_byte(whole[7]))) {
        return;
    }
    const Type& type = st.m_Expr->m_Type;
    if (type.m_Name.Empty() || type.ContainsLinear()) {
        return;
    }
    // Deleting discard can impose a result-free requirement on callers.
    // Query the same storage as borrowing, including associated types, without
    // publishing any obligations. Phantom arguments carry no such duty.
    if (generic_function && !result_storage) {
        result_storage.emplace(program, *generic_function, true, [](uint64_t) {});
    }
    if (result_storage ? result_storage->MayStoreResult(type) : type.ContainsResult()) {
        return;
    }
    // Explicit early destruction (`discard move x`) and borrow/view termination
    // (`discard r`) are intentional lifetime boundaries rather than ignored results.
    if (st.m_Expr->m_Kind == Expr::Kind::Move && (!type.Copyable() || type.NeedsCleanup())) {
        return;
    }
    if (st.m_Expr->m_Kind == Expr::Kind::Name && (type.Reference() || type.ContainsBorrow())) {
        return;
    }
    static constexpr std::initializer_list<std::string_view> kNeedlessDiscardWords = {
        "ignore", "ignored", "silent", "suppress", "keep", "placeholder", "todo", "fixme",
    };
    if (permits_prose(rules.discard) &&
        (has_intentional_comment(source, index, st.m_Span, "W0938", "needless_discard",
                                 kNeedlessDiscardWords) ||
         has_intentional_comment(source, index, st.m_Span, "W0928", "needless_discard",
                                 kNeedlessDiscardWords))) {
        return;
    }
    const std::string_view text = source.m_Text;
    size_t remove_end = st.m_Span.m_Start + 7;
    while (remove_end < st.m_Expr->m_Span.m_Start && remove_end < text.size() &&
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
    Span span = {st.m_Span.m_Start, st.m_Span.m_Start + 7};
    if (remove_end == st.m_Expr->m_Span.m_Start) {
        span = {st.m_Span.m_Start, remove_end};
        fix = std::string{};
    }
    std::string msg = type.m_Name == "void"
                          ? "needless `discard` on `void` expression; drop `discard`"
                          : "needless `discard` on non-result value of type `" +
                                DisplayDiagnosticType(program, type) + "`; drop `discard`";
    Diagnostic d;
    d.m_Message = std::move(msg);
    d.m_Span = span;
    d.m_Fix = std::move(fix);
    rules.report(std::move(d), diagnostic_rules::needless_discard, rules.discard, st.m_Span,
                 current_fn_span);
}

void check_redundant_return_move_expr(const Source& source, const SourceIndex& index,
                                      UnitRules& rules, const std::vector<Span>& merged_inactive,
                                      Span current_fn_span, const E& root_expr, Span statement) {
    VisitReturnMoveTargets(root_expr, [&](const E& e) {
        if (!e || span_is_inactive(merged_inactive, e->m_Span)) {
            return;
        }
        if (e->m_Kind != Expr::Kind::Move || e->m_Args.size() != 1 || !e->m_Args[0]) {
            return;
        }
        const Expr& inner = *e->m_Args[0];
        if (e->m_Span.m_Start >= inner.m_Span.m_Start || e->m_Span.m_End > source.m_Text.size()) {
            return;
        }
        const auto whole = text_of(source, e->m_Span);
        if (!whole.starts_with("move") || (whole.size() > 4 && word_byte(whole[4]))) {
            return;
        }
        if (!inner.m_IsPlace || inner.m_Type.Copyable() || !ReturnMovePlace(inner)) {
            return;
        }
        const Expr* root = &inner;
        while (root->m_Kind == Expr::Kind::Member && !root->m_Args.empty() && root->m_Args[0]) {
            root = root->m_Args[0].Get();
        }
        if (root->m_Text.empty() || root->m_Text[0] == '$') {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kRedundantMoveWords = {
            "explicit",
            "keep",
        };
        if (permits_prose(rules.move) &&
            has_intentional_comment(source, index, e->m_Span, "W0939", "redundant_return_move",
                                    kRedundantMoveWords)) {
            return;
        }
        const std::string_view text = source.m_Text;
        size_t remove_end = e->m_Span.m_Start + 4;
        while (remove_end < inner.m_Span.m_Start && remove_end < text.size() &&
               (text[remove_end] == ' ' || text[remove_end] == '\t' || text[remove_end] == '\r' ||
                text[remove_end] == '\n')) {
            ++remove_end;
        }
        std::optional<std::string> fix;
        Span span = {e->m_Span.m_Start, e->m_Span.m_Start + 4};
        if (remove_end == inner.m_Span.m_Start) {
            span = {e->m_Span.m_Start, remove_end};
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
    if (!f.m_PublicSymbol || !f.m_ReceiverViewWritten || !f.m_ExportedReceiverView.m_Active ||
        !f.m_InferredReceiverView.m_Active ||
        f.m_ReceiverViewSpan.m_End <= f.m_ReceiverViewSpan.m_Start) {
        return;
    }
    // Only suggest narrowing when the body itself respects the written view.
    for (const auto& used : f.m_InferredReceiverView.m_Entries) {
        if (!rv_entry_covered_by(f.m_ExportedReceiverView, used)) {
            return;
        }
    }
    bool strictly_wider = false;
    for (const auto& allow : f.m_ExportedReceiverView.m_Entries) {
        if (!rv_entry_covered_by(f.m_InferredReceiverView, allow)) {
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
    if (has_intentional_comment(source, index, f.m_ReceiverViewSpan, "W0929", "receiver_view",
                                kReceiverViewWords, f.m_Doc) ||
        has_intentional_comment(source, index, f.m_Span, "W0929", "receiver_view",
                                kReceiverViewWords, f.m_Doc)) {
        return;
    }
    const std::string narrowed = format_receiver_view(program, f, f.m_InferredReceiverView);
    if (narrowed.empty()) {
        return;
    }
    emit_lint(source, out, "W0929",
              "receiver view is wider than needed by method body; narrow to `" + narrowed + "`",
              f.m_ReceiverViewSpan, narrowed);
}

} // namespace Agni
