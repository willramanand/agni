#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni {

bool Checker::text_operand(const Expr& e) {
    return (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Text) ||
           (e.m_Kind == Expr::Kind::Binary && e.m_Interpolation);
}
// D601 / D607 (history.md#string-format Typing): `+` on text and `$"..."` fold to one static
// literal when every operand is constant text. Runtime text has no allocation-free value:
// `+` refuses it for good (D601); interpolation waits for R5 handlers (D600, D562).
void Checker::concatenate_text(E& e) {
    const Type view = StringViewType(program, s, e->m_Span);
    if (aborted()) {
        return;
    }
    if (e->m_Interpolation && !e->m_LinkName.Empty()) {
        fail_nonthrowing(s, "E0901",
                         "interpolation alignment and format need a handler target such as "
                         "`buf.try_write($\"...\")`",
                         {e->m_FieldIndices[0], e->m_FieldIndices[1]});
        return;
    }
    for (auto& operand : e->m_Args) {
        if (e->m_Interpolation) {
            expression(operand);
        } else {
            expression(operand, view);
        }
        if (aborted()) {
            return;
        }
        if (operand->m_Kind == Expr::Kind::Integer && operand->m_Literal == Expr::Literal::Text) {
            continue;
        }
        if (e->m_Interpolation) {
            fail_nonthrowing(s, "E0901",
                             "runtime interpolation needs a handler target such as "
                             "`buf.try_write($\"...\")`; $\"...\" folds only when every hole is "
                             "constant text",
                             operand->m_Span);
            return;
        }
        fail_nonthrowing(s, "E0102",
                         "'+' joins only constant text; runtime text needs $\"{a}{b}\" into a "
                         "target or String.append",
                         operand->m_Span);
        return;
    }
    // Grow the longer side in place: a long left chain folds in linear time, and a deep
    // `$"{...}"` nest moves its inner text up instead of copying it per level.
    auto& left = e->m_Args[0]->m_Text;
    auto& right = e->m_Args[1]->m_Text;
    std::string folded;
    if (left.size() >= right.size()) {
        left += right;
        folded = std::move(left);
    } else {
        right.insert(0, left);
        folded = std::move(right);
    }
    e->m_Args.clear();
    e->m_Kind = Expr::Kind::Integer;
    e->m_Literal = Expr::Literal::Text;
    e->m_Text = std::move(folded);
    e->m_Interpolation = false;
    e->m_Type = view;
}
// A syntactic copy of a receiver path (`buf`, `self.buf`, `*p`), else nullptr: the handler
// lowering names the receiver once per step, so only side-effect-free paths qualify.
E Checker::receiver_path(const Expr& e) const {
    if (e.m_Kind != Expr::Kind::Name && e.m_Kind != Expr::Kind::Member && e.m_Kind != Expr::Kind::Dereference) {
        return nullptr;
    }
    auto copy = make_expr();
    copy->m_Kind = e.m_Kind;
    copy->m_Text = e.m_Text;
    copy->m_Span = e.m_Span;
    copy->m_Parenthesized = e.m_Parenthesized;
    copy->m_ModuleSegments = e.m_ModuleSegments;
    for (const auto& arg : e.m_Args) {
        auto part = receiver_path(*arg);
        if (!part) {
            return nullptr;
        }
        copy->m_Args.push_back(std::move(part));
    }
    return copy;
}
E Checker::handler_number(uint64_t value, Span span) const {
    auto e = make_expr();
    e->m_Kind = Expr::Kind::Integer;
    e->m_Text = std::to_string(value);
    e->m_Span = span;
    return e;
}
E Checker::handler_cast(E value, const char* type) const {
    auto cast = make_expr();
    cast->m_Kind = Expr::Kind::Cast;
    cast->m_Span = value->m_Span;
    cast->m_CastType = Type{type};
    cast->m_Args.push_back(std::move(value));
    return cast;
}
Checker::HoleFormat Checker::hole_format(const Expr& join) {
    HoleFormat out;
    if (join.m_LinkName.Empty()) {
        return out;
    }
    const Span span = {join.m_FieldIndices[0], join.m_FieldIndices[1]};
    std::string_view text = join.m_LinkName;
    const auto colon = text.find(':');
    auto align = text.substr(0, colon);
    if (!align.empty()) {
        align.remove_prefix(1); // the ','
        while (!align.empty() && (align.front() == ' ' || align.front() == '\t')) {
            align.remove_prefix(1);
        }
        while (!align.empty() && (align.back() == ' ' || align.back() == '\t')) {
            align.remove_suffix(1);
        }
        bool negative = false;
        if (!align.empty() && (align.front() == '-' || align.front() == '+')) {
            negative = align.front() == '-';
            align.remove_prefix(1);
        }
        uint64_t magnitude = 0;
        const auto [end, error] =
            std::from_chars(align.data(), align.data() + align.size(), magnitude);
        if (align.empty() || error != std::errc{} || end != align.data() + align.size() ||
            magnitude > 999999999) {
            fail_nonthrowing(s, "E0125",
                             "interpolation alignment must be an integer literal within +-999999999",
                             span);
            return out;
        }
        out.align =
            negative ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
    }
    if (colon == std::string_view::npos) {
        return out;
    }
    const auto format = text.substr(colon + 1);
    if (format.empty() || std::string_view("DXxBF").find(format[0]) == std::string_view::npos) {
        if (!format.empty() &&
            std::string_view("EeG").find(format[0]) != std::string_view::npos) {
            fail_nonthrowing(s, "E0901",
                             "float format specifiers `E e G` are not implemented yet; floats take "
                             "`F[n]` or no specifier",
                             span);
            return out;
        }
        fail_nonthrowing(
            s, "E0125",
            "unknown format specifier; integers take `D`, `X`, `x` or `B`, floats `F`", span);
        return out;
    }
    out.spec = format[0];
    const auto digits = format.substr(1);
    out.has_digits = !digits.empty();
    if (!digits.empty()) {
        const auto [end, error] =
            std::from_chars(digits.data(), digits.data() + digits.size(), out.digits);
        if (error != std::errc{} || end != digits.data() + digits.size() ||
            out.digits > 999999999) {
            fail_nonthrowing(s, "E0125",
                             "format precision must be a decimal number from 0 to 999999999",
                             span);
            return out;
        }
    }
    return out;
}
// R5.9a (history.md#string-format Handlers, D608 / D610 / D842): `buf.try_write($"a{x,4:X}b")`
// on a `std::fmt::Buffer` becomes `buf.fmt_finish(buf.fmt_begin(), buf.fmt_literal("a"),
// buf.fmt_unsigned(..), ..)`, a call whose `Slice<bool>` of steps all run left to right before
// the receiver borrow (operands_first): every hole runs once even after an overflow. SA.6 slice
// 2 (D-C295): std's `fmt::Handler` marker interface; null while std::fmt is not loaded (then no
// type is a handler).
const Interface* Checker::handler_marker() const {
    return program.LangInterface(LangItem::Handler);
}
const Interface* Checker::describe_interface() const {
    return program.LangInterface(LangItem::Describe);
}
bool Checker::interpolation_handler(E& e) {
    // `buf.try_write(..)` / `s.write(..)` on a local parses as a dotted Call (args = the
    // arguments); `self.buf.try_write(..)` / `(*p).write(..)` as a MethodCall (args[0] =
    // receiver); `String.format(..)` as a qualified Call on `std::string::String`.
    // The receiver probe runs on a copy; `e` is rewritten only once the target is confirmed,
    // so unrelated calls keep their original AST shape.
    if (e->m_TypeArgs && !e->m_TypeArgs->empty()) {
        return false;
    }
    const auto dot = e->m_Text.find_last_of('.');
    const bool dotted = e->m_Kind == Expr::Kind::Call;
    if (dot == std::string::npos && dotted) {
        return false;
    }
    const std::string_view method =
        dotted ? std::string_view(e->m_Text).substr(dot + 1) : std::string_view(e->m_Text);
    const bool is_try_write = method == "try_write";
    const bool is_write = method == "write";
    const bool is_format = dotted && method == "format";
    if (!is_try_write && !is_write && !is_format) {
        return false;
    }
    const auto is_std_string_name = [&](const std::string& type_name) {
        if (auto member = FindModuleMember(program, unit, type_name)) {
            return member->first->m_Name == "std.string" && member->second == "String";
        }
        if (const auto* sym = FindImportedSymbol(unit, type_name)) {
            return sym->m_Kind == Unit::ImportedSymbol::Kind::Structure && sym->m_Name == "String" &&
                   program.m_Units[sym->m_Unit]->m_Module.m_Name == "std.string";
        }
        return unit.m_Module.m_Name == "std.string" && type_name == "String";
    };
    const auto dotted_receiver = [&] {
        auto receiver = make_expr();
        receiver->m_Kind = Expr::Kind::Name;
        receiver->m_Text = e->m_Text.substr(0, dot);
        receiver->m_Span = e->m_Span;
        return receiver;
    };
    const Span span = e->m_Span;
    std::string format_tmp;
    std::string format_type_prefix;
    E receiver;
    E chain;
    if (is_format) {
        if (e->m_Args.size() != 1 || !text_operand(*e->m_Args[0]) || scopes.HasLocalRoot(e->m_Text)) {
            return false;
        }
        format_type_prefix = e->m_Text.substr(0, dot);
        if (!is_std_string_name(format_type_prefix)) {
            return false;
        }
        format_tmp = "$fmt" + std::to_string(print_handlers++);
        receiver = make_expr();
        receiver->m_Kind = Expr::Kind::Name;
        receiver->m_Text = format_tmp;
        receiver->m_Span = span;
        chain = std::move(e->m_Args[0]);
    } else if (dotted) {
        if (e->m_Args.size() != 1 || !text_operand(*e->m_Args[0]) || !scopes.HasLocalRoot(e->m_Text)) {
            return false;
        }
        E probe = dotted_receiver();
        expression(probe);
        if (aborted()) {
            return false;
        }
        const Type* target = &probe->m_Type;
        while (target->Reference() || target->m_Form == Type::Form::Owner) {
            target = target->m_Element.get();
        }
        const auto* marker = handler_marker();
        if (target->m_Form != Type::Form::Named || !marker || !satisfies(*target, marker)) {
            return false;
        }
        if (is_write && !is_owned_string_type(*target)) {
            return false;
        }
        receiver = dotted_receiver();
        chain = std::move(e->m_Args[0]);
    } else {
        if (e->m_Args.size() != 2 || !text_operand(*e->m_Args[1])) {
            return false;
        }
        E probe = receiver_path(*e->m_Args[0]);
        if (!probe) {
            return false;
        }
        expression(probe);
        if (aborted()) {
            return false;
        }
        const Type* target = &probe->m_Type;
        while (target->Reference() || target->m_Form == Type::Form::Owner) {
            target = target->m_Element.get();
        }
        const auto* marker = handler_marker();
        if (target->m_Form != Type::Form::Named || !marker || !satisfies(*target, marker)) {
            return false;
        }
        if (is_write && !is_owned_string_type(*target)) {
            return false;
        }
        receiver = std::move(e->m_Args[0]);
        chain = std::move(e->m_Args[1]);
    }
    // The left spine of the `+` chain, last piece first: each join's right operand with
    // the join's `,alignment:format`, then the leading text segment.
    std::vector<std::pair<E, HoleFormat>> pieces;
    E* node = &chain;
    while ((*node)->m_Kind == Expr::Kind::Binary && (*node)->m_Interpolation) {
        auto fmt = hole_format(**node);
        if (aborted()) {
            return false;
        }
        pieces.emplace_back(std::move((*node)->m_Args[1]), fmt);
        node = &(*node)->m_Args[0];
    }
    pieces.emplace_back(std::move(*node), HoleFormat{});
    std::reverse(pieces.begin(), pieces.end());
    const auto step = [&](const char* step_method) {
        auto call = make_expr();
        call->m_Kind = Expr::Kind::MethodCall;
        call->m_Text = step_method;
        call->m_Span = span;
        call->m_Args.push_back(receiver_path(*receiver));
        return call;
    };
    auto finish = step("fmt_finish");
    finish->m_OperandsFirst = true;
    finish->m_Args.push_back(step("fmt_begin"));
    for (auto& [value, format] : pieces) {
        const bool literal = value->m_Kind == Expr::Kind::Integer &&
                             value->m_Literal == Expr::Literal::Text && format.align == 0 &&
                             format.spec == 0;
        if (literal) {
            if (!value->m_Text.empty()) {
                auto call = step("fmt_literal");
                call->m_Args.push_back(std::move(value));
                finish->m_Args.push_back(std::move(call));
            }
            continue;
        }
        const Span at = value->m_Span;
        expression(value);
        if (aborted()) {
            return false;
        }
        value->m_Prechecked = true;
        const Type type = value->m_Type;
        const auto align = [&](Expr& call) {
            auto number = handler_number(
                static_cast<uint64_t>(format.align < 0 ? -format.align : format.align), at);
            if (format.align < 0) {
                auto negate = make_expr();
                negate->m_Kind = Expr::Kind::Unary;
                negate->m_Text = "-";
                negate->m_Span = at;
                negate->m_Args.push_back(std::move(number));
                number = std::move(negate);
            }
            call.m_Args.push_back(std::move(number));
        };
        if (type.m_Form == Type::Form::Named && type.Integer()) {
            if (type.Bits() > 64) {
                fail_nonthrowing(s, "E0901", "128-bit interpolation holes are not implemented yet",
                                 at);
                return false;
            }
            if (format.spec == 'F') {
                fail_nonthrowing(
                    s, "E0125",
                    "`F` formats float holes; integer holes take `D`, `X`, `x` or `B`", at);
                return false;
            }
            const char spec = format.spec ? format.spec : 'D';
            // Signed: std prints `X` / `x` / `B` as the two's-complement bits of the
            // hole's own width (.NET), so the width travels along.
            const bool signed_hole = type.SignedInt();
            auto call = step(signed_hole ? "fmt_signed" : "fmt_unsigned");
            call->m_Args.push_back(handler_cast(std::move(value), signed_hole ? "i64" : "u64"));
            if (signed_hole) {
                call->m_Args.push_back(handler_number(static_cast<uint64_t>(type.Bits()), at));
            }
            align(*call);
            call->m_Args.push_back(handler_number(static_cast<unsigned char>(spec), at));
            call->m_Args.push_back(handler_number(format.digits, at));
            finish->m_Args.push_back(std::move(call));
            continue;
        }
        // R5.9b (D1115 / D1116): `{v}` = shortest round trip, `{v:F3}` = fixed, `F` alone
        // = `F2` (.NET); f32 travels as its exact f64 with its width, for its own digits.
        if (type.m_Form == Type::Form::Named && type.Floating()) {
            if (format.spec != 0 && format.spec != 'F') {
                fail_nonthrowing(s, "E0125",
                                 "float holes take `F[n]` or no specifier; `D`, `X`, `x` and `B` "
                                 "format integers",
                                 at);
                return false;
            }
            const bool single = type == Type{"f32"};
            auto call = step("fmt_float");
            call->m_Args.push_back(single ? handler_cast(std::move(value), "f64")
                                        : std::move(value));
            call->m_Args.push_back(handler_number(single ? 32 : 64, at));
            align(*call);
            call->m_Args.push_back(handler_number(static_cast<unsigned char>(format.spec), at));
            call->m_Args.push_back(handler_number(
                format.spec == 'F' && !format.has_digits ? 2 : format.digits, at));
            finish->m_Args.push_back(std::move(call));
            continue;
        }
        // SA.7 (D-C304): a named type conforming to `fmt::Describe` (`String`, `io::Error`,
        // user error types) formats as its `description()` text; no name match. A type
        // parameter bounded by it (`T: fmt::Describe`) qualifies and lowers to the bound call.
        const bool nameable = type.m_Form == Type::Form::Named || type.m_Form == Type::Form::Parameter;
        const auto* describe = nameable ? describe_interface() : nullptr;
        const bool described = describe && satisfies(type, describe);
        const bool text = type.StringView() || described;
        if (format.spec != 0 && (text || type == Type{"bool"} || type.Character())) {
            fail_nonthrowing(s, "E0125",
                             "format specifiers apply to integer and float holes only; bool, char "
                             "and text holes take an alignment alone",
                             at);
            return false;
        }
        if (text) {
            if (described) {
                auto view = make_expr();
                view->m_Kind = Expr::Kind::MethodCall;
                view->m_Text = "description";
                view->m_Span = at;
                view->m_Args.push_back(std::move(value));
                value = std::move(view);
            }
            auto call = step("fmt_text");
            call->m_Args.push_back(std::move(value));
            align(*call);
            finish->m_Args.push_back(std::move(call));
            continue;
        }
        if (type == Type{"bool"} || type.Character()) {
            auto call = step(type.Character() ? "fmt_char" : "fmt_bool");
            call->m_Args.push_back(std::move(value));
            align(*call);
            finish->m_Args.push_back(std::move(call));
            continue;
        }
        if (value->m_Kind == Expr::Kind::Name && value->m_Text == "$e") {
            fail_nonthrowing(
                s, "E0107",
                "main's error type cannot be printed: 'fails E' needs an integer, bool, "
                "char, text or a type conforming to 'fmt::Describe'",
                at);
            return false;
        }
        fail_nonthrowing(s, "E0102",
                         "this hole type cannot be formatted: holes take integers, floats, bool, "
                         "char, StringView or a type conforming to 'fmt::Describe'",
                         at);
        return false;
    }
    // The steps travel as one `Slice<bool>` view of a caller temp array (the R5.8a pack
    // form; std spells no `params`, which tools/fmt-cx does not parse yet).
    auto literal = make_expr();
    literal->m_Kind = Expr::Kind::ArrayLiteral;
    literal->m_Span = span;
    for (size_t i = 1; i < finish->m_Args.size(); ++i) {
        literal->m_Args.push_back(std::move(finish->m_Args[i]));
    }
    finish->m_Args.resize(1);
    auto pack = make_expr();
    pack->m_Kind = Expr::Kind::Borrow;
    pack->m_Text = "&";
    pack->m_Span = span;
    pack->m_ParamsPack = true;
    pack->m_Args.push_back(std::move(literal));
    finish->m_Args.push_back(std::move(pack));
    if (is_try_write) {
        e = std::move(finish);
        return true;
    }
    const auto make_builtin_assert = [&](bool holds, const std::string& link_msg) {
        auto cond = make_expr();
        cond->m_Kind = Expr::Kind::Boolean;
        cond->m_Text = holds ? "true" : "false";
        cond->m_Span = span;
        cond->m_Type = Type{"bool"};
        cond->m_Constant = Wide{holds ? 1 : 0};
        cond->m_Prechecked = true;
        auto check = make_expr();
        check->m_Kind = Expr::Kind::PointerMethod;
        check->m_Text = "assert";
        check->m_LinkName = link_msg;
        check->m_Span = span;
        check->m_Type = Type{"void"};
        check->m_Prechecked = true;
        check->m_Args.push_back(std::move(cond));
        return check;
    };
    const auto wrap_panic_on_err = [&](E attempt, const char* oom_msg) {
        auto ok_arm = MakeMatchArm();
        ok_arm->m_Span = span;
        ok_arm->m_Variant = ".ok";
        ok_arm->m_Positional = true;
        ok_arm->m_Expr = make_builtin_assert(true, oom_msg);

        auto err_arm = MakeMatchArm();
        err_arm->m_Span = span;
        err_arm->m_Wildcard = true;
        err_arm->m_Expr =
            make_builtin_assert(false, std::string("P0009: assertion failed: ") + oom_msg);

        auto checked = make_expr();
        checked->m_Kind = Expr::Kind::Match;
        checked->m_Span = span;
        checked->m_Args.push_back(std::move(attempt));
        checked->m_Arms.push_back(std::move(ok_arm));
        checked->m_Arms.push_back(std::move(err_arm));
        return checked;
    };
    if (is_write) {
        e = wrap_panic_on_err(std::move(finish), "String.write: out of memory");
        return true;
    }
    // `String.format($"...")`: `{ var $fmtN = String.new(); <checked write>; move $fmtN }`
    // packaged in a single-arm wildcard match so value/expression contexts accept it uniformly.
    auto init = make_expr();
    init->m_Kind = Expr::Kind::Call;
    init->m_Text = format_type_prefix + ".new";
    init->m_ModuleSegments = e->m_ModuleSegments;
    init->m_Span = span;
    auto binding = MakeStmt();
    binding->m_Kind = Stmt::Kind::Binding;
    binding->m_Span = span;
    binding->m_Name = format_tmp;
    binding->m_MutableBinding = true;
    binding->m_Expr = std::move(init);
    auto write_stmt = MakeStmt();
    write_stmt->m_Kind = Stmt::Kind::Expression;
    write_stmt->m_Span = span;
    write_stmt->m_Expr = wrap_panic_on_err(std::move(finish), "String.format: out of memory");
    auto body = MakeStmt();
    body->m_Kind = Stmt::Kind::Block;
    body->m_Span = span;
    body->m_Statements.push_back(std::move(binding));
    body->m_Statements.push_back(std::move(write_stmt));
    auto out_name = make_expr();
    out_name->m_Kind = Expr::Kind::Name;
    out_name->m_Text = format_tmp;
    out_name->m_Span = span;
    auto moved = make_expr();
    moved->m_Kind = Expr::Kind::Move;
    moved->m_Text = "move";
    moved->m_Span = span;
    moved->m_Args.push_back(std::move(out_name));
    auto arm = MakeMatchArm();
    arm->m_Span = span;
    arm->m_Wildcard = true;
    arm->m_Body = std::move(body);
    arm->m_Expr = std::move(moved);
    auto outer = make_expr();
    outer->m_Kind = Expr::Kind::Match;
    outer->m_Span = span;
    outer->m_Args.push_back(handler_number(0, span));
    outer->m_Arms.push_back(std::move(arm));
    e = std::move(outer);
    return true;
}
// Only name the operand type once expression checking has resolved it. A missing
// enclosing failure contract is diagnosed before inspecting the operand.
void Checker::reject_try(diagnostic_rules::Rule rule, const Expr& attempt,
                             std::string message, std::string note,
                             const Expr* operand) {
    auto diagnostic = diagnostic_rules::error(s, rule, attempt.m_Span, std::move(message),
                                              attempt.m_Kind == Expr::Kind::New   ? "try-new"
                                              : attempt.m_Text == "$return" ? "return"
                                                                          : "try",
                                              std::move(note));
    auto& origins = diagnostic.m_Facts->m_Origin;
    if (operand) {
        const auto& t = operand->m_Type;
        origins.push_back(
            {"expression", s.Locate(operand->m_Span),
             t.m_Form == Type::Form::Result
                 ? "this expression fails with " + DisplayDiagnosticType(program, *t.m_Error)
                 : "this expression has type " + DisplayDiagnosticType(program, t)});
    }
    if (current_function && current_function->m_Body) {
        Span signature{current_function->m_Span.m_Start, current_function->m_Body->m_Span.m_Start};
        if (signature.m_Start < signature.m_End && signature.m_End <= s.m_Text.size()) {
            origins.push_back({"contract", s.Locate(signature),
                               result.m_Form == Type::Form::Result
                                   ? "the enclosing function returns " +
                                         DisplayDiagnosticType(program, result)
                                   : "this function has no failure contract"});
        }
    }
    record_stop(s, std::move(diagnostic));
    return;
}

}  // namespace Agni
