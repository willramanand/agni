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
    return (e.kind == Expr::Integer && e.literal == Expr::Literal::Text) ||
           (e.kind == Expr::Binary && e.interpolation);
}
// D601 / D607 (history.md#string-format Typing): `+` on text and `$"..."` fold to one static
// literal when every operand is constant text. Runtime text has no allocation-free value:
// `+` refuses it for good (D601); interpolation waits for R5 handlers (D600, D562).
void Checker::concatenate_text(E& e) {
    const Type view = StringViewType(program, s, e->span);
    if (aborted()) {
        return;
    }
    if (e->interpolation && !e->link_name.Empty()) {
        fail_nonthrowing(s, "E0901",
                         "interpolation alignment and format need a handler target such as "
                         "`buf.try_write($\"...\")`",
                         {e->field_indices[0], e->field_indices[1]});
        return;
    }
    for (auto& operand : e->args) {
        if (e->interpolation) {
            expression(operand);
        } else {
            expression(operand, view);
        }
        if (aborted()) {
            return;
        }
        if (operand->kind == Expr::Integer && operand->literal == Expr::Literal::Text) {
            continue;
        }
        if (e->interpolation) {
            fail_nonthrowing(s, "E0901",
                             "runtime interpolation needs a handler target such as "
                             "`buf.try_write($\"...\")`; $\"...\" folds only when every hole is "
                             "constant text",
                             operand->span);
            return;
        }
        fail_nonthrowing(s, "E0102",
                         "'+' joins only constant text; runtime text needs $\"{a}{b}\" into a "
                         "target or String.append",
                         operand->span);
        return;
    }
    // Grow the longer side in place: a long left chain folds in linear time, and a deep
    // `$"{...}"` nest moves its inner text up instead of copying it per level.
    auto& left = e->args[0]->text;
    auto& right = e->args[1]->text;
    std::string folded;
    if (left.size() >= right.size()) {
        left += right;
        folded = std::move(left);
    } else {
        right.insert(0, left);
        folded = std::move(right);
    }
    e->args.clear();
    e->kind = Expr::Integer;
    e->literal = Expr::Literal::Text;
    e->text = std::move(folded);
    e->interpolation = false;
    e->type = view;
}
// A syntactic copy of a receiver path (`buf`, `self.buf`, `*p`), else nullptr: the handler
// lowering names the receiver once per step, so only side-effect-free paths qualify.
E Checker::receiver_path(const Expr& e) const {
    if (e.kind != Expr::Name && e.kind != Expr::Member && e.kind != Expr::Dereference) {
        return nullptr;
    }
    auto copy = make_expr();
    copy->kind = e.kind;
    copy->text = e.text;
    copy->span = e.span;
    copy->parenthesized = e.parenthesized;
    copy->module_segments = e.module_segments;
    for (const auto& arg : e.args) {
        auto part = receiver_path(*arg);
        if (!part) {
            return nullptr;
        }
        copy->args.push_back(std::move(part));
    }
    return copy;
}
E Checker::handler_number(uint64_t value, Span span) const {
    auto e = make_expr();
    e->kind = Expr::Integer;
    e->text = std::to_string(value);
    e->span = span;
    return e;
}
E Checker::handler_cast(E value, const char* type) const {
    auto cast = make_expr();
    cast->kind = Expr::Cast;
    cast->span = value->span;
    cast->cast_type = Type{type};
    cast->args.push_back(std::move(value));
    return cast;
}
Checker::HoleFormat Checker::hole_format(const Expr& join) {
    HoleFormat out;
    if (join.link_name.Empty()) {
        return out;
    }
    const Span span = {join.field_indices[0], join.field_indices[1]};
    std::string_view text = join.link_name;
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
    return program.lang_interface(LangItem::Handler);
}
const Interface* Checker::describe_interface() const {
    return program.lang_interface(LangItem::Describe);
}
bool Checker::interpolation_handler(E& e) {
    // `buf.try_write(..)` / `s.write(..)` on a local parses as a dotted Call (args = the
    // arguments); `self.buf.try_write(..)` / `(*p).write(..)` as a MethodCall (args[0] =
    // receiver); `String.format(..)` as a qualified Call on `std::string::String`.
    // The receiver probe runs on a copy; `e` is rewritten only once the target is confirmed,
    // so unrelated calls keep their original AST shape.
    if (e->type_args && !e->type_args->empty()) {
        return false;
    }
    const auto dot = e->text.find_last_of('.');
    const bool dotted = e->kind == Expr::Call;
    if (dot == std::string::npos && dotted) {
        return false;
    }
    const std::string_view method =
        dotted ? std::string_view(e->text).substr(dot + 1) : std::string_view(e->text);
    const bool is_try_write = method == "try_write";
    const bool is_write = method == "write";
    const bool is_format = dotted && method == "format";
    if (!is_try_write && !is_write && !is_format) {
        return false;
    }
    const auto is_std_string_name = [&](const std::string& type_name) {
        if (auto member = FindModuleMember(program, unit, type_name)) {
            return member->first->name == "std.string" && member->second == "String";
        }
        if (const auto* sym = FindImportedSymbol(unit, type_name)) {
            return sym->kind == Unit::ImportedSymbol::Structure && sym->name == "String" &&
                   program.units[sym->unit]->module.name == "std.string";
        }
        return unit.module.name == "std.string" && type_name == "String";
    };
    const auto dotted_receiver = [&] {
        auto receiver = make_expr();
        receiver->kind = Expr::Name;
        receiver->text = e->text.substr(0, dot);
        receiver->span = e->span;
        return receiver;
    };
    const Span span = e->span;
    std::string format_tmp;
    std::string format_type_prefix;
    E receiver;
    E chain;
    if (is_format) {
        if (e->args.size() != 1 || !text_operand(*e->args[0]) || scopes.HasLocalRoot(e->text)) {
            return false;
        }
        format_type_prefix = e->text.substr(0, dot);
        if (!is_std_string_name(format_type_prefix)) {
            return false;
        }
        format_tmp = "$fmt" + std::to_string(print_handlers++);
        receiver = make_expr();
        receiver->kind = Expr::Name;
        receiver->text = format_tmp;
        receiver->span = span;
        chain = std::move(e->args[0]);
    } else if (dotted) {
        if (e->args.size() != 1 || !text_operand(*e->args[0]) || !scopes.HasLocalRoot(e->text)) {
            return false;
        }
        E probe = dotted_receiver();
        expression(probe);
        if (aborted()) {
            return false;
        }
        const Type* target = &probe->type;
        while (target->reference() || target->form == Type::Owner) {
            target = target->element.get();
        }
        const auto* marker = handler_marker();
        if (target->form != Type::Named || !marker || !satisfies(*target, marker)) {
            return false;
        }
        if (is_write && !is_owned_string_type(*target)) {
            return false;
        }
        receiver = dotted_receiver();
        chain = std::move(e->args[0]);
    } else {
        if (e->args.size() != 2 || !text_operand(*e->args[1])) {
            return false;
        }
        E probe = receiver_path(*e->args[0]);
        if (!probe) {
            return false;
        }
        expression(probe);
        if (aborted()) {
            return false;
        }
        const Type* target = &probe->type;
        while (target->reference() || target->form == Type::Owner) {
            target = target->element.get();
        }
        const auto* marker = handler_marker();
        if (target->form != Type::Named || !marker || !satisfies(*target, marker)) {
            return false;
        }
        if (is_write && !is_owned_string_type(*target)) {
            return false;
        }
        receiver = std::move(e->args[0]);
        chain = std::move(e->args[1]);
    }
    // The left spine of the `+` chain, last piece first: each join's right operand with
    // the join's `,alignment:format`, then the leading text segment.
    std::vector<std::pair<E, HoleFormat>> pieces;
    E* node = &chain;
    while ((*node)->kind == Expr::Binary && (*node)->interpolation) {
        auto fmt = hole_format(**node);
        if (aborted()) {
            return false;
        }
        pieces.emplace_back(std::move((*node)->args[1]), fmt);
        node = &(*node)->args[0];
    }
    pieces.emplace_back(std::move(*node), HoleFormat{});
    std::reverse(pieces.begin(), pieces.end());
    const auto step = [&](const char* step_method) {
        auto call = make_expr();
        call->kind = Expr::MethodCall;
        call->text = step_method;
        call->span = span;
        call->args.push_back(receiver_path(*receiver));
        return call;
    };
    auto finish = step("fmt_finish");
    finish->operands_first = true;
    finish->args.push_back(step("fmt_begin"));
    for (auto& [value, format] : pieces) {
        const bool literal = value->kind == Expr::Integer &&
                             value->literal == Expr::Literal::Text && format.align == 0 &&
                             format.spec == 0;
        if (literal) {
            if (!value->text.empty()) {
                auto call = step("fmt_literal");
                call->args.push_back(std::move(value));
                finish->args.push_back(std::move(call));
            }
            continue;
        }
        const Span at = value->span;
        expression(value);
        if (aborted()) {
            return false;
        }
        value->prechecked = true;
        const Type type = value->type;
        const auto align = [&](Expr& call) {
            auto number = handler_number(
                static_cast<uint64_t>(format.align < 0 ? -format.align : format.align), at);
            if (format.align < 0) {
                auto negate = make_expr();
                negate->kind = Expr::Unary;
                negate->text = "-";
                negate->span = at;
                negate->args.push_back(std::move(number));
                number = std::move(negate);
            }
            call.args.push_back(std::move(number));
        };
        if (type.form == Type::Named && type.integer()) {
            if (type.bits() > 64) {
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
            const bool signed_hole = type.signed_int();
            auto call = step(signed_hole ? "fmt_signed" : "fmt_unsigned");
            call->args.push_back(handler_cast(std::move(value), signed_hole ? "i64" : "u64"));
            if (signed_hole) {
                call->args.push_back(handler_number(static_cast<uint64_t>(type.bits()), at));
            }
            align(*call);
            call->args.push_back(handler_number(static_cast<unsigned char>(spec), at));
            call->args.push_back(handler_number(format.digits, at));
            finish->args.push_back(std::move(call));
            continue;
        }
        // R5.9b (D1115 / D1116): `{v}` = shortest round trip, `{v:F3}` = fixed, `F` alone
        // = `F2` (.NET); f32 travels as its exact f64 with its width, for its own digits.
        if (type.form == Type::Named && type.floating()) {
            if (format.spec != 0 && format.spec != 'F') {
                fail_nonthrowing(s, "E0125",
                                 "float holes take `F[n]` or no specifier; `D`, `X`, `x` and `B` "
                                 "format integers",
                                 at);
                return false;
            }
            const bool single = type == Type{"f32"};
            auto call = step("fmt_float");
            call->args.push_back(single ? handler_cast(std::move(value), "f64")
                                        : std::move(value));
            call->args.push_back(handler_number(single ? 32 : 64, at));
            align(*call);
            call->args.push_back(handler_number(static_cast<unsigned char>(format.spec), at));
            call->args.push_back(handler_number(
                format.spec == 'F' && !format.has_digits ? 2 : format.digits, at));
            finish->args.push_back(std::move(call));
            continue;
        }
        // SA.7 (D-C304): a named type conforming to `fmt::Describe` (`String`, `io::Error`,
        // user error types) formats as its `description()` text; no name match. A type
        // parameter bounded by it (`T: fmt::Describe`) qualifies and lowers to the bound call.
        const bool nameable = type.form == Type::Named || type.form == Type::Parameter;
        const auto* describe = nameable ? describe_interface() : nullptr;
        const bool described = describe && satisfies(type, describe);
        const bool text = type.string_view() || described;
        if (format.spec != 0 && (text || type == Type{"bool"} || type.character())) {
            fail_nonthrowing(s, "E0125",
                             "format specifiers apply to integer and float holes only; bool, char "
                             "and text holes take an alignment alone",
                             at);
            return false;
        }
        if (text) {
            if (described) {
                auto view = make_expr();
                view->kind = Expr::MethodCall;
                view->text = "description";
                view->span = at;
                view->args.push_back(std::move(value));
                value = std::move(view);
            }
            auto call = step("fmt_text");
            call->args.push_back(std::move(value));
            align(*call);
            finish->args.push_back(std::move(call));
            continue;
        }
        if (type == Type{"bool"} || type.character()) {
            auto call = step(type.character() ? "fmt_char" : "fmt_bool");
            call->args.push_back(std::move(value));
            align(*call);
            finish->args.push_back(std::move(call));
            continue;
        }
        if (value->kind == Expr::Name && value->text == "$e") {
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
    literal->kind = Expr::ArrayLiteral;
    literal->span = span;
    for (size_t i = 1; i < finish->args.size(); ++i) {
        literal->args.push_back(std::move(finish->args[i]));
    }
    finish->args.resize(1);
    auto pack = make_expr();
    pack->kind = Expr::Borrow;
    pack->text = "&";
    pack->span = span;
    pack->params_pack = true;
    pack->args.push_back(std::move(literal));
    finish->args.push_back(std::move(pack));
    if (is_try_write) {
        e = std::move(finish);
        return true;
    }
    const auto make_builtin_assert = [&](bool holds, const std::string& link_msg) {
        auto cond = make_expr();
        cond->kind = Expr::Boolean;
        cond->text = holds ? "true" : "false";
        cond->span = span;
        cond->type = Type{"bool"};
        cond->constant = Wide{holds ? 1 : 0};
        cond->prechecked = true;
        auto check = make_expr();
        check->kind = Expr::PointerMethod;
        check->text = "assert";
        check->link_name = link_msg;
        check->span = span;
        check->type = Type{"void"};
        check->prechecked = true;
        check->args.push_back(std::move(cond));
        return check;
    };
    const auto wrap_panic_on_err = [&](E attempt, const char* oom_msg) {
        auto ok_arm = make_match_arm();
        ok_arm->span = span;
        ok_arm->variant = ".ok";
        ok_arm->positional = true;
        ok_arm->expr = make_builtin_assert(true, oom_msg);

        auto err_arm = make_match_arm();
        err_arm->span = span;
        err_arm->wildcard = true;
        err_arm->expr =
            make_builtin_assert(false, std::string("P0009: assertion failed: ") + oom_msg);

        auto checked = make_expr();
        checked->kind = Expr::Match;
        checked->span = span;
        checked->args.push_back(std::move(attempt));
        checked->arms.push_back(std::move(ok_arm));
        checked->arms.push_back(std::move(err_arm));
        return checked;
    };
    if (is_write) {
        e = wrap_panic_on_err(std::move(finish), "String.write: out of memory");
        return true;
    }
    // `String.format($"...")`: `{ var $fmtN = String.new(); <checked write>; move $fmtN }`
    // packaged in a single-arm wildcard match so value/expression contexts accept it uniformly.
    auto init = make_expr();
    init->kind = Expr::Call;
    init->text = format_type_prefix + ".new";
    init->module_segments = e->module_segments;
    init->span = span;
    auto binding = make_stmt();
    binding->kind = Stmt::Binding;
    binding->span = span;
    binding->name = format_tmp;
    binding->mutable_binding = true;
    binding->expr = std::move(init);
    auto write_stmt = make_stmt();
    write_stmt->kind = Stmt::Expression;
    write_stmt->span = span;
    write_stmt->expr = wrap_panic_on_err(std::move(finish), "String.format: out of memory");
    auto body = make_stmt();
    body->kind = Stmt::Block;
    body->span = span;
    body->statements.push_back(std::move(binding));
    body->statements.push_back(std::move(write_stmt));
    auto out_name = make_expr();
    out_name->kind = Expr::Name;
    out_name->text = format_tmp;
    out_name->span = span;
    auto moved = make_expr();
    moved->kind = Expr::Move;
    moved->text = "move";
    moved->span = span;
    moved->args.push_back(std::move(out_name));
    auto arm = make_match_arm();
    arm->span = span;
    arm->wildcard = true;
    arm->body = std::move(body);
    arm->expr = std::move(moved);
    auto outer = make_expr();
    outer->kind = Expr::Match;
    outer->span = span;
    outer->args.push_back(handler_number(0, span));
    outer->arms.push_back(std::move(arm));
    e = std::move(outer);
    return true;
}
// Only name the operand type once expression checking has resolved it. A missing
// enclosing failure contract is diagnosed before inspecting the operand.
void Checker::reject_try(diagnostic_rules::Rule rule, const Expr& attempt,
                             std::string message, std::string note,
                             const Expr* operand) {
    auto diagnostic = diagnostic_rules::error(s, rule, attempt.span, std::move(message),
                                              attempt.kind == Expr::New   ? "try-new"
                                              : attempt.text == "$return" ? "return"
                                                                          : "try",
                                              std::move(note));
    auto& origins = diagnostic.m_Facts->m_Origin;
    if (operand) {
        const auto& t = operand->type;
        origins.push_back(
            {"expression", s.Locate(operand->span),
             t.form == Type::Result
                 ? "this expression fails with " + display_diagnostic_type(program, *t.error)
                 : "this expression has type " + display_diagnostic_type(program, t)});
    }
    if (current_function && current_function->body) {
        Span signature{current_function->span.m_Start, current_function->body->span.m_Start};
        if (signature.m_Start < signature.m_End && signature.m_End <= s.m_Text.size()) {
            origins.push_back({"contract", s.Locate(signature),
                               result.form == Type::Result
                                   ? "the enclosing function returns " +
                                         display_diagnostic_type(program, result)
                                   : "this function has no failure contract"});
        }
    }
    record_stop(s, std::move(diagnostic));
    return;
}

}  // namespace Agni
