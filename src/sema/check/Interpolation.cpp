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

namespace Agni
{

auto Checker::TextOperand(const Expr& e) -> bool
{
    return (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Text) ||
           (e.m_Kind == Expr::Kind::Binary && e.m_Interpolation);
}
// D601 / D607 (history.md#string-format Typing): `+` on text and `$"..."` fold to one static
// literal when every operand is constant text. Runtime text has no allocation-free value:
// `+` refuses it for good (D601); interpolation waits for R5 handlers (D600, D562).
void Checker::ConcatenateText(E& e)
{
    const Type k_View = StringViewType(m_Program, m_S, e->m_Span);
    if (Aborted())
    {
        return;
    }
    if (e->m_Interpolation && !e->m_LinkName.Empty())
    {
        FailNonthrowing(m_S, "E0901",
                        "interpolation alignment and format need a handler target such as "
                        "`buf.try_write($\"...\")`",
                        {e->m_FieldIndices[0], e->m_FieldIndices[1]});
        return;
    }
    for (auto& operand : e->m_Args)
    {
        if (e->m_Interpolation)
        {
            Expression(operand);
        }
        else
        {
            Expression(operand, k_View);
        }
        if (Aborted())
        {
            return;
        }
        if (operand->m_Kind == Expr::Kind::Integer && operand->m_Literal == Expr::Literal::Text)
        {
            continue;
        }
        if (e->m_Interpolation)
        {
            FailNonthrowing(m_S, "E0901",
                            "runtime interpolation needs a handler target such as "
                            "`buf.try_write($\"...\")`; $\"...\" folds only when every hole is "
                            "constant text",
                            operand->m_Span);
            return;
        }
        FailNonthrowing(m_S, "E0102",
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
    if (left.size() >= right.size())
    {
        left += right;
        folded = std::move(left);
    }
    else
    {
        right.insert(0, left);
        folded = std::move(right);
    }
    e->m_Args.clear();
    e->m_Kind = Expr::Kind::Integer;
    e->m_Literal = Expr::Literal::Text;
    e->m_Text = std::move(folded);
    e->m_Interpolation = false;
    e->m_Type = k_View;
}
// A syntactic copy of a receiver path (`buf`, `self.buf`, `*p`), else nullptr: the handler
// lowering names the receiver once per step, so only side-effect-free paths qualify.
auto Checker::ReceiverPath(const Expr& e) const -> E
{
    if (e.m_Kind != Expr::Kind::Name && e.m_Kind != Expr::Kind::Member && e.m_Kind != Expr::Kind::Dereference)
    {
        return nullptr;
    }
    auto copy = MakeExpr();
    copy->m_Kind = e.m_Kind;
    copy->m_Text = e.m_Text;
    copy->m_Span = e.m_Span;
    copy->m_Parenthesized = e.m_Parenthesized;
    copy->m_ModuleSegments = e.m_ModuleSegments;
    copy->m_TypeLevelPath = e.m_TypeLevelPath;
    copy->m_OwnerTypeArgs = e.m_OwnerTypeArgs;
    for (const auto& arg : e.m_Args)
    {
        auto part = ReceiverPath(*arg);
        if (!part)
        {
            return nullptr;
        }
        copy->m_Args.push_back(std::move(part));
    }
    return copy;
}
auto Checker::HandlerNumber(uint64_t value, Span span) const -> E
{
    auto e = MakeExpr();
    e->m_Kind = Expr::Kind::Integer;
    e->m_Text = std::to_string(value);
    e->m_Span = span;
    return e;
}
auto Checker::HandlerCast(E value, const char* type) const -> E
{
    auto cast = MakeExpr();
    cast->m_Kind = Expr::Kind::Cast;
    cast->m_Span = value->m_Span;
    cast->m_CastType = Type{type};
    cast->m_Args.push_back(std::move(value));
    return cast;
}
auto Checker::ParseHoleFormat(const Expr& join) -> Checker::HoleFormat
{
    HoleFormat out;
    if (join.m_LinkName.Empty())
    {
        return out;
    }
    const Span k_Span = {join.m_FieldIndices[0], join.m_FieldIndices[1]};
    const std::string_view k_Text = join.m_LinkName;
    const auto k_Colon = k_Text.find(':');
    auto align = k_Text.substr(0, k_Colon);
    if (!align.empty())
    {
        align.remove_prefix(1); // the ','
        while (!align.empty() && (align.front() == ' ' || align.front() == '\t'))
        {
            align.remove_prefix(1);
        }
        while (!align.empty() && (align.back() == ' ' || align.back() == '\t'))
        {
            align.remove_suffix(1);
        }
        bool negative = false;
        if (!align.empty() && (align.front() == '-' || align.front() == '+'))
        {
            negative = align.front() == '-';
            align.remove_prefix(1);
        }
        uint64_t magnitude = 0;
        const auto [k_End, k_Error] = std::from_chars(align.data(), align.data() + align.size(), magnitude);
        if (align.empty() || k_Error != std::errc{} || k_End != align.data() + align.size() || magnitude > 999999999)
        {
            FailNonthrowing(m_S, "E0125", "interpolation alignment must be an integer literal within +-999999999",
                            k_Span);
            return out;
        }
        out.m_Align = negative ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
    }
    if (k_Colon == std::string_view::npos)
    {
        return out;
    }
    const auto k_Format = k_Text.substr(k_Colon + 1);
    if (k_Format.empty() || std::string_view("DXxBF").find(k_Format[0]) == std::string_view::npos)
    {
        if (!k_Format.empty() && std::string_view("EeG").find(k_Format[0]) != std::string_view::npos)
        {
            FailNonthrowing(m_S, "E0901",
                            "float format specifiers `E e G` are not implemented yet; floats take "
                            "`F[n]` or no specifier",
                            k_Span);
            return out;
        }
        FailNonthrowing(m_S, "E0125", "unknown format specifier; integers take `D`, `X`, `x` or `B`, floats `F`",
                        k_Span);
        return out;
    }
    out.m_Spec = k_Format[0];
    const auto k_Digits = k_Format.substr(1);
    out.m_HasDigits = !k_Digits.empty();
    if (!k_Digits.empty())
    {
        const auto [k_End, k_Error] = std::from_chars(k_Digits.data(), k_Digits.data() + k_Digits.size(), out.m_Digits);
        if (k_Error != std::errc{} || k_End != k_Digits.data() + k_Digits.size() || out.m_Digits > 999999999)
        {
            FailNonthrowing(m_S, "E0125", "format precision must be a decimal number from 0 to 999999999", k_Span);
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
auto Checker::HandlerMarker() const -> const Interface*
{
    return m_Program.LangInterface(LangItem::Handler);
}
auto Checker::DescribeInterface() const -> const Interface*
{
    return m_Program.LangInterface(LangItem::Describe);
}
auto Checker::InterpolationHandler(E& e) -> bool
{
    // `buf.try_write(..)` / `s.write(..)` on a local parses as a dotted Call (args = the
    // arguments); `self.buf.try_write(..)` / `(*p).write(..)` as a MethodCall (args[0] =
    // receiver); `String.format(..)` as a qualified Call on `std::string::String`.
    // The receiver probe runs on a copy; `e` is rewritten only once the target is confirmed,
    // so unrelated calls keep their original AST shape.
    if (e->m_TypeArgs && !e->m_TypeArgs->empty())
    {
        return false;
    }
    const auto k_Dot = e->m_Text.find_last_of('.');
    const bool k_Dotted = e->m_Kind == Expr::Kind::Call;
    if (k_Dot == std::string::npos && k_Dotted)
    {
        return false;
    }
    const std::string_view k_Method =
        k_Dotted ? std::string_view(e->m_Text).substr(k_Dot + 1) : std::string_view(e->m_Text);
    const bool k_IsTryWrite = k_Method == "try_write";
    const bool k_IsWrite = k_Method == "write";
    const bool k_IsFormat = k_Dotted && k_Method == "format";
    if (!k_IsTryWrite && !k_IsWrite && !k_IsFormat)
    {
        return false;
    }
    const auto k_IsStdStringName = [&](const std::string& typeName)
    {
        if (auto member = FindModuleMember(m_Program, m_Unit, typeName))
        {
            return member->first->m_Name == "std.string" && member->second == "String";
        }
        if (const auto* sym = FindImportedSymbol(m_Unit, typeName))
        {
            return sym->m_Kind == Unit::ImportedSymbol::Kind::Structure && sym->m_Name == "String" &&
                   m_Program.m_Units[sym->m_Unit]->m_Module.m_Name == "std.string";
        }
        return m_Unit.m_Module.m_Name == "std.string" && typeName == "String";
    };
    const auto k_DottedReceiver = [&]
    {
        auto receiver = MakeExpr();
        receiver->m_Kind = Expr::Kind::Name;
        receiver->m_Text = e->m_Text.substr(0, k_Dot);
        receiver->m_Span = e->m_Span;
        return receiver;
    };
    const Span k_Span = e->m_Span;
    std::string formatTmp;
    std::string formatTypePrefix;
    std::optional<Type> handlerTargetType;
    E receiver;
    E chain;
    if (k_IsFormat)
    {
        if (e->m_Args.size() != 1 || !TextOperand(*e->m_Args[0]) || m_Scopes.HasLocalRoot(e->m_Text))
        {
            return false;
        }
        formatTypePrefix = e->m_Text.substr(0, k_Dot);
        if (!k_IsStdStringName(formatTypePrefix))
        {
            return false;
        }
        handlerTargetType = Type{"std.string.String"};
        formatTmp = "$fmt" + std::to_string(m_PrintHandlers++);
        receiver = MakeExpr();
        receiver->m_Kind = Expr::Kind::Name;
        receiver->m_Text = formatTmp;
        receiver->m_Span = k_Span;
        chain = std::move(e->m_Args[0]);
    }
    else if (k_Dotted)
    {
        if (e->m_Args.size() != 1 || !TextOperand(*e->m_Args[0]) || !m_Scopes.HasLocalRoot(e->m_Text))
        {
            return false;
        }
        E probe = k_DottedReceiver();
        Expression(probe);
        if (Aborted())
        {
            return false;
        }
        const Type* target = &probe->m_Type;
        while (target->Reference() || target->m_Form == Type::Form::Owner)
        {
            target = target->m_Element.get();
        }
        const auto* marker = HandlerMarker();
        if (target->m_Form != Type::Form::Named || !marker || !Satisfies(*target, marker))
        {
            return false;
        }
        if (k_IsWrite && !IsOwnedStringType(*target))
        {
            return false;
        }
        handlerTargetType = *target;
        receiver = k_DottedReceiver();
        chain = std::move(e->m_Args[0]);
    }
    else
    {
        if (e->m_Args.size() != 2 || !TextOperand(*e->m_Args[1]))
        {
            return false;
        }
        E probe = ReceiverPath(*e->m_Args[0]);
        if (!probe)
        {
            return false;
        }
        Expression(probe);
        if (Aborted())
        {
            return false;
        }
        const Type* target = &probe->m_Type;
        while (target->Reference() || target->m_Form == Type::Form::Owner)
        {
            target = target->m_Element.get();
        }
        const auto* marker = HandlerMarker();
        if (target->m_Form != Type::Form::Named || !marker || !Satisfies(*target, marker))
        {
            return false;
        }
        if (k_IsWrite && !IsOwnedStringType(*target))
        {
            return false;
        }
        handlerTargetType = *target;
        receiver = std::move(e->m_Args[0]);
        chain = std::move(e->m_Args[1]);
    }
    // The left spine of the `+` chain, last piece first: each join's right operand with
    // the join's `,alignment:format`, then the leading text segment.
    std::vector<std::pair<E, HoleFormat>> pieces;
    E* node = &chain;
    while ((*node)->m_Kind == Expr::Kind::Binary && (*node)->m_Interpolation)
    {
        const auto k_Fmt = ParseHoleFormat(**node);
        if (Aborted())
        {
            return false;
        }
        pieces.emplace_back(std::move((*node)->m_Args[1]), k_Fmt);
        node = &(*node)->m_Args[0];
    }
    pieces.emplace_back(std::move(*node), HoleFormat{});
    std::reverse(pieces.begin(), pieces.end());
    const auto k_Step = [&](const char* stepMethod)
    {
        auto call = MakeExpr();
        call->m_Kind = Expr::Kind::MethodCall;
        call->m_Text = stepMethod;
        call->m_Span = k_Span;
        call->m_Args.push_back(ReceiverPath(*receiver));
        return call;
    };
    auto finish = k_Step("fmt_finish");
    finish->m_OperandsFirst = true;
    finish->m_Args.push_back(k_Step("fmt_begin"));
    for (auto& [value, format] : pieces)
    {
        const bool k_Literal = value->m_Kind == Expr::Kind::Integer && value->m_Literal == Expr::Literal::Text &&
                               format.m_Align == 0 && format.m_Spec == 0;
        if (k_Literal)
        {
            if (!value->m_Text.empty())
            {
                auto call = k_Step("fmt_literal");
                call->m_Args.push_back(std::move(value));
                finish->m_Args.push_back(std::move(call));
            }
            continue;
        }
        const Span k_At = value->m_Span;
        Expression(value);
        if (Aborted())
        {
            return false;
        }
        value->m_Prechecked = true;
        const Type k_Type = value->m_Type;
        const auto k_Align = [&](Expr& call)
        {
            auto number =
                HandlerNumber(static_cast<uint64_t>(format.m_Align < 0 ? -format.m_Align : format.m_Align), k_At);
            if (format.m_Align < 0)
            {
                auto negate = MakeExpr();
                negate->m_Kind = Expr::Kind::Unary;
                negate->m_Text = "-";
                negate->m_Span = k_At;
                negate->m_Args.push_back(std::move(number));
                number = std::move(negate);
            }
            call.m_Args.push_back(std::move(number));
        };
        if (k_Type.m_Form == Type::Form::Named && k_Type.Integer())
        {
            if (k_Type.Bits() > 64)
            {
                if (format.m_Spec == 'F')
                {
                    FailNonthrowing(m_S, "E0125", "`F` formats float holes; integer holes take `D`, `X`, `x` or `B`",
                                    k_At);
                    return false;
                }
                // FR-509: route decimal i128/u128 holes through Formatter.write_i128 / write_u128.
                const char* method = k_Type.SignedInt() ? "write_i128" : "write_u128";
                if (handlerTargetType && HasMethod(*handlerTargetType, method) && format.m_Align == 0 &&
                    (format.m_Spec == 0 || format.m_Spec == 'D'))
                {
                    auto call = k_Step(method);
                    call->m_Args.push_back(std::move(value));
                    finish->m_Args.push_back(std::move(call));
                    continue;
                }
                FailNonthrowing(m_S, "E0901",
                                "128-bit interpolation holes require a Formatter target (`" + std::string(method) +
                                    "`) without alignment/radix specifiers, or formatting via `std::fmt::Display`",
                                k_At);
                return false;
            }
            if (format.m_Spec == 'F')
            {
                FailNonthrowing(m_S, "E0125", "`F` formats float holes; integer holes take `D`, `X`, `x` or `B`", k_At);
                return false;
            }
            const char k_Spec = format.m_Spec ? format.m_Spec : 'D';
            // Signed: std prints `X` / `x` / `B` as the two's-complement bits of the
            // hole's own width (.NET), so the width travels along.
            const bool k_SignedHole = k_Type.SignedInt();
            auto call = k_Step(k_SignedHole ? "fmt_signed" : "fmt_unsigned");
            call->m_Args.push_back(HandlerCast(std::move(value), k_SignedHole ? "i64" : "u64"));
            if (k_SignedHole)
            {
                call->m_Args.push_back(HandlerNumber(static_cast<uint64_t>(k_Type.Bits()), k_At));
            }
            k_Align(*call);
            call->m_Args.push_back(HandlerNumber(static_cast<unsigned char>(k_Spec), k_At));
            call->m_Args.push_back(HandlerNumber(format.m_Digits, k_At));
            finish->m_Args.push_back(std::move(call));
            continue;
        }
        // R5.9b (D1115 / D1116): `{v}` = shortest round trip, `{v:F3}` = fixed, `F` alone
        // = `F2` (.NET); f32 travels as its exact f64 with its width, for its own digits.
        if (k_Type.m_Form == Type::Form::Named && k_Type.Floating())
        {
            if (format.m_Spec != 0 && format.m_Spec != 'F')
            {
                FailNonthrowing(m_S, "E0125",
                                "float holes take `F[n]` or no specifier; `D`, `X`, `x` and `B` "
                                "format integers",
                                k_At);
                return false;
            }
            const bool k_Narrow = k_Type != Type{"f64"};
            auto call = k_Step("fmt_float");
            call->m_Args.push_back(k_Narrow ? HandlerCast(std::move(value), "f64") : std::move(value));
            call->m_Args.push_back(HandlerNumber(k_Narrow ? 32 : 64, k_At));
            k_Align(*call);
            call->m_Args.push_back(HandlerNumber(static_cast<unsigned char>(format.m_Spec), k_At));
            call->m_Args.push_back(
                HandlerNumber(format.m_Spec == 'F' && !format.m_HasDigits ? 2 : format.m_Digits, k_At));
            finish->m_Args.push_back(std::move(call));
            continue;
        }
        // SA.7 (D-C304): a named type conforming to `fmt::Describe` (`String`, `io::Error`,
        // user error types) formats as its `description()` text; no name match. A type
        // parameter bounded by it (`T: fmt::Describe`) qualifies and lowers to the bound call.
        const bool k_Nameable = k_Type.m_Form == Type::Form::Named || k_Type.m_Form == Type::Form::Parameter;
        const auto* describe = k_Nameable ? DescribeInterface() : nullptr;
        const bool k_Described = describe && Satisfies(k_Type, describe);
        const bool k_Text = k_Type.StringView() || k_Described;
        if (format.m_Spec != 0 && (k_Text || k_Type == Type{"bool"} || k_Type.Character()))
        {
            FailNonthrowing(m_S, "E0125",
                            "format specifiers apply to integer and float holes only; bool, char "
                            "and text holes take an alignment alone",
                            k_At);
            return false;
        }
        if (k_Text)
        {
            if (k_Described)
            {
                auto view = MakeExpr();
                view->m_Kind = Expr::Kind::MethodCall;
                view->m_Text = "description";
                view->m_Span = k_At;
                view->m_Args.push_back(std::move(value));
                value = std::move(view);
            }
            auto call = k_Step("fmt_text");
            call->m_Args.push_back(std::move(value));
            k_Align(*call);
            finish->m_Args.push_back(std::move(call));
            continue;
        }
        if (k_Type == Type{"bool"} || k_Type.Character())
        {
            auto call = k_Step(k_Type.Character() ? "fmt_char" : "fmt_bool");
            call->m_Args.push_back(std::move(value));
            k_Align(*call);
            finish->m_Args.push_back(std::move(call));
            continue;
        }
        if (value->m_Kind == Expr::Kind::Name && value->m_Text == "$e")
        {
            FailNonthrowing(m_S, "E0107",
                            "main's error type cannot be printed: 'fails E' needs an integer, bool, "
                            "char, text or a type conforming to 'fmt::Describe'",
                            k_At);
            return false;
        }
        std::string hint;
        bool attachFix = false;
        if (k_Type.Reference() && k_Type.m_Element)
        {
            const Type* inner = k_Type.m_Element.get();
            size_t depth = 1;
            while (inner->Reference() && inner->m_Element)
            {
                inner = inner->m_Element.get();
                ++depth;
            }
            const bool k_InnerNameable = inner->m_Form == Type::Form::Named || inner->m_Form == Type::Form::Parameter;
            const auto* innerDescribe = k_InnerNameable ? DescribeInterface() : nullptr;
            const bool k_InnerInteger = inner->m_Form == Type::Form::Named && inner->Integer();
            const bool k_InnerFloating = inner->m_Form == Type::Form::Named && inner->Floating();
            const bool k_InnerNumeric = k_InnerInteger || k_InnerFloating;
            const bool k_InnerFormattable = k_InnerNumeric ||
                                            (inner->m_Form == Type::Form::Named &&
                                             (*inner == Type{"bool"} || inner->Character() || inner->StringView())) ||
                                            (innerDescribe && Satisfies(*inner, innerDescribe));
            if (k_InnerFormattable)
            {
                if (depth > 1)
                {
                    hint = "; note: dereference the nested reference";
                }
                else if (k_InnerNumeric)
                {
                    bool formatCompatible = true;
                    if (k_InnerInteger)
                    {
                        if (format.m_Spec == 'F')
                        {
                            formatCompatible = false;
                        }
                        else if (inner->Bits() > 64)
                        {
                            const char* method = inner->SignedInt() ? "write_i128" : "write_u128";
                            formatCompatible = handlerTargetType && HasMethod(*handlerTargetType, method) &&
                                               format.m_Align == 0 && (format.m_Spec == 0 || format.m_Spec == 'D');
                        }
                    }
                    else
                    {
                        formatCompatible = format.m_Spec == 0 || format.m_Spec == 'F';
                    }

                    if (!formatCompatible)
                    {
                        if (k_InnerInteger && inner->Bits() > 64 && format.m_Spec != 'F')
                        {
                            const char* method = inner->SignedInt() ? "write_i128" : "write_u128";
                            hint = "; note: dereferencing yields a 128-bit integer, which requires a Formatter target "
                                   "(`" +
                                   std::string(method) + "`) without alignment/radix specifiers";
                        }
                        else if (k_InnerInteger)
                        {
                            hint = "; note: dereferencing yields an integer, which takes `D`, `X`, `x` or `B` "
                                   "(not `F`)";
                        }
                        else
                        {
                            hint = "; note: dereferencing yields a float, which takes `F[n]` or no specifier "
                                   "(`D`, `X`, `x` and `B` format integers)";
                        }
                    }
                    else if (value->m_Kind == Expr::Kind::Name && !value->m_Text.empty())
                    {
                        hint = "; note: dereference the reference with '*" + value->m_Text + "'";
                        attachFix = value->m_Span.m_Start < value->m_Span.m_End;
                    }
                    else
                    {
                        hint = "; note: dereference the reference with '*'";
                    }
                }
                else
                {
                    hint = value->m_Kind == Expr::Kind::Name && !value->m_Text.empty()
                               ? "; note: dereference the reference with '*" + value->m_Text + "'"
                               : "; note: dereference the reference with '*'";
                }
            }
        }
        Diagnostic diag;
        diag.m_Code = "E0102";
        diag.m_Message = "this hole type cannot be formatted: holes take integers, floats, bool, "
                         "char, StringView or a type conforming to 'fmt::Describe'" +
                         hint;
        diag.m_Span = k_At;
        diag.m_Location = m_S.Locate(k_At);
        if (attachFix)
        {
            diag.m_Fix = "*" + value->m_Text;
            diag.m_FixRange = value->m_Span;
        }
        RecordStop(m_S, std::move(diag));
        return false;
    }
    // The steps travel as one `Slice<bool>` view of a caller temp array (the R5.8a pack
    // form; std spells no `params`, which tools/fmt does not parse yet).
    auto literal = MakeExpr();
    literal->m_Kind = Expr::Kind::ArrayLiteral;
    literal->m_Span = k_Span;
    for (size_t i = 1; i < finish->m_Args.size(); ++i)
    {
        literal->m_Args.push_back(std::move(finish->m_Args[i]));
    }
    finish->m_Args.resize(1);
    auto pack = MakeExpr();
    pack->m_Kind = Expr::Kind::Borrow;
    pack->m_Text = "&";
    pack->m_Span = k_Span;
    pack->m_ParamsPack = true;
    pack->m_Args.push_back(std::move(literal));
    finish->m_Args.push_back(std::move(pack));
    if (k_IsTryWrite)
    {
        e = std::move(finish);
        return true;
    }
    const auto k_MakeBuiltinAssert = [&](bool holds, const std::string& linkMsg)
    {
        auto cond = MakeExpr();
        cond->m_Kind = Expr::Kind::Boolean;
        cond->m_Text = holds ? "true" : "false";
        cond->m_Span = k_Span;
        cond->m_Type = Type{"bool"};
        cond->m_Constant = Wide{holds ? 1 : 0};
        cond->m_Prechecked = true;
        auto check = MakeExpr();
        check->m_Kind = Expr::Kind::PointerMethod;
        check->m_Text = "assert";
        check->m_LinkName = linkMsg;
        check->m_Span = k_Span;
        check->m_Type = Type{"void"};
        check->m_Prechecked = true;
        check->m_Args.push_back(std::move(cond));
        return check;
    };
    const auto k_WrapPanicOnErr = [&](E attempt, const char* oomMsg)
    {
        auto okArm = MakeMatchArm();
        okArm->m_Span = k_Span;
        okArm->m_Variant = ".ok";
        okArm->m_Positional = true;
        okArm->m_Expr = k_MakeBuiltinAssert(true, oomMsg);

        auto errArm = MakeMatchArm();
        errArm->m_Span = k_Span;
        errArm->m_Wildcard = true;
        errArm->m_Expr = k_MakeBuiltinAssert(false, std::string("P0009: assertion failed: ") + oomMsg);

        auto checked = MakeExpr();
        checked->m_Kind = Expr::Kind::Match;
        checked->m_Span = k_Span;
        checked->m_Args.push_back(std::move(attempt));
        checked->m_Arms.push_back(std::move(okArm));
        checked->m_Arms.push_back(std::move(errArm));
        return checked;
    };
    if (k_IsWrite)
    {
        e = k_WrapPanicOnErr(std::move(finish), "String.write: out of memory");
        return true;
    }
    // `String.format($"...")`: `{ var $fmtN = String.new(); <checked write>; move $fmtN }`
    // packaged in a single-arm wildcard match so value/expression contexts accept it uniformly.
    auto init = MakeExpr();
    init->m_Kind = Expr::Kind::Call;
    init->m_Text = formatTypePrefix + ".new";
    init->m_ModuleSegments = e->m_ModuleSegments;
    init->m_TypeLevelPath = e->m_TypeLevelPath;
    init->m_Span = k_Span;
    auto binding = MakeStmt();
    binding->m_Kind = Stmt::Kind::Binding;
    binding->m_Span = k_Span;
    binding->m_Name = formatTmp;
    binding->m_MutableBinding = true;
    binding->m_Expr = std::move(init);
    auto writeStmt = MakeStmt();
    writeStmt->m_Kind = Stmt::Kind::Expression;
    writeStmt->m_Span = k_Span;
    writeStmt->m_Expr = k_WrapPanicOnErr(std::move(finish), "String.format: out of memory");
    auto body = MakeStmt();
    body->m_Kind = Stmt::Kind::Block;
    body->m_Span = k_Span;
    body->m_Statements.push_back(std::move(binding));
    body->m_Statements.push_back(std::move(writeStmt));
    auto outName = MakeExpr();
    outName->m_Kind = Expr::Kind::Name;
    outName->m_Text = formatTmp;
    outName->m_Span = k_Span;
    auto moved = MakeExpr();
    moved->m_Kind = Expr::Kind::Move;
    moved->m_Text = "move";
    moved->m_Span = k_Span;
    moved->m_Args.push_back(std::move(outName));
    auto arm = MakeMatchArm();
    arm->m_Span = k_Span;
    arm->m_Wildcard = true;
    arm->m_Body = std::move(body);
    arm->m_Expr = std::move(moved);
    auto outer = MakeExpr();
    outer->m_Kind = Expr::Kind::Match;
    outer->m_Span = k_Span;
    outer->m_Args.push_back(HandlerNumber(0, k_Span));
    outer->m_Arms.push_back(std::move(arm));
    e = std::move(outer);
    return true;
}
// Only name the operand type once expression checking has resolved it. A missing
// enclosing failure contract is diagnosed before inspecting the operand.
void Checker::RejectTry(DiagnosticRules::Rule rule, const Expr& attempt, std::string message, std::string note,
                        const Expr* operand)
{
    auto diagnostic = DiagnosticRules::Error(m_S, rule, attempt.m_Span, std::move(message),
                                             attempt.m_Kind == Expr::Kind::New ? "try-new"
                                             : attempt.m_Text == "$return"     ? "return"
                                                                               : "try",
                                             std::move(note));
    if (diagnostic.m_Facts)
    {
        auto& origins = diagnostic.m_Facts->m_Origin;
        if (operand)
        {
            const auto& t = operand->m_Type;
            origins.push_back({"expression", m_S.Locate(operand->m_Span),
                               t.m_Form == Type::Form::Result
                                   ? "this expression fails with " + DisplayDiagnosticType(m_Program, *t.m_Error)
                                   : "this expression has type " + DisplayDiagnosticType(m_Program, t)});
        }
        if (m_CurrentFunction && m_CurrentFunction->m_Body)
        {
            const Span k_Signature{m_CurrentFunction->m_Span.m_Start, m_CurrentFunction->m_Body->m_Span.m_Start};
            if (k_Signature.m_Start < k_Signature.m_End && k_Signature.m_End <= m_S.m_Text.size())
            {
                origins.push_back({"contract", m_S.Locate(k_Signature),
                                   m_Result.m_Form == Type::Form::Result
                                       ? "the enclosing function returns " + DisplayDiagnosticType(m_Program, m_Result)
                                       : "this function has no failure contract"});
            }
        }
    }
    RecordStop(m_S, std::move(diagnostic));
}

} // namespace Agni
