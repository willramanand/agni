#include "sema/generics/ConstArguments.hpp"

#include <cstddef>
#include <string>
#include <string_view>

#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/LengthFolding.hpp"
#include "sema/types/Resolve.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
struct ConstArgFold
{
    Wide m_Value = 0;
    bool m_Parametric = false;
};

auto AbsWide(Wide value) -> UnsignedWide
{
    return value < 0 ? static_cast<UnsignedWide>(-value) : static_cast<UnsignedWide>(value);
}

auto FoldConstArgNode(Program& program, Unit& unit, const Expr& e, const LocalNames* locals, Source& source)
    -> ConstArgFold
{
    const UnsignedWide k_MaxLiteral = (UnsignedWide{1} << 128U) - 1;
    const UnsignedWide k_MaxMag = UnsignedWide{1} << 128U;
    if (e.m_Kind == Expr::Kind::Integer)
    {
        if (e.m_Literal == Expr::Literal::Text || e.m_Literal == Expr::Literal::Bytes ||
            e.m_Literal == Expr::Literal::CText || e.m_Literal == Expr::Literal::WText ||
            e.m_Literal == Expr::Literal::DirEntries)
        {
            RecordThreadStop(source, "E0102", "a const generic argument must be an integer, not a string literal",
                             e.m_Span);
            return {};
        }
        if (e.m_Literal == Expr::Literal::Char || e.m_Literal == Expr::Literal::Byte)
        {
            RecordThreadStop(source, "E0102", "a const generic argument must be an integer, not a character literal",
                             e.m_Span);
            return {};
        }
        const std::string& text = e.m_Text;
        unsigned base = 10;
        size_t at = 0;
        if (text.starts_with("0x") || text.starts_with("0b"))
        {
            base = text[1] == 'x' ? 16 : 2;
            at = 2;
        }
        if (at == text.size())
        {
            RecordThreadStop(source, "E0003", "integer literal requires digits", e.m_Span);
            return {};
        }
        UnsignedWide value = 0;
        bool previousDigit = false;
        for (; at < text.size(); ++at)
        {
            const char k_C = text[at];
            if (k_C == '_')
            {
                if (!previousDigit || at + 1 == text.size())
                {
                    RecordThreadStop(source, "E0003", "numeric separators must occur between digits", e.m_Span);
                    return {};
                }
                previousDigit = false;
                continue;
            }
            const unsigned k_Digit = k_C >= '0' && k_C <= '9'   ? static_cast<unsigned>(k_C - '0')
                                     : k_C >= 'a' && k_C <= 'f' ? static_cast<unsigned>(k_C - 'a' + 10)
                                     : k_C >= 'A' && k_C <= 'F' ? static_cast<unsigned>(k_C - 'A' + 10)
                                                                : 99;
            if (k_Digit >= base)
            {
                RecordThreadStop(source, "E0003", "invalid const generic argument literal", e.m_Span);
                return {};
            }
            if (value > (k_MaxLiteral - k_Digit) / base)
            {
                RecordThreadStop(source, "E0501", "const generic argument literal exceeds 2^128 - 1", e.m_Span);
                return {};
            }
            value = value * base + k_Digit;
            previousDigit = true;
        }
        return {static_cast<Wide>(value), false};
    }
    else if (e.m_Kind == Expr::Kind::Name)
    {
        if (const auto* p = ConstParameter(program, e.m_Text))
        {
            if (!IsConstArgument(p->m_Type))
            {
                return {0, true};
            }
            return {ConstArgumentValue(p->m_Type), false};
        }
        const auto k_Found =
            FindCheckedIntConstant(program, unit, e.m_Text, e.m_Span, locals, "const generic argument", true);
        if (HasThreadBail() || !k_Found)
        {
            return {};
        }
        return {*k_Found, false};
    }
    else if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "-" && !e.m_Args.empty() && e.m_Args[0])
    {
        const ConstArgFold k_Child = FoldConstArgNode(program, unit, *e.m_Args[0], locals, source);
        if (HasThreadBail())
        {
            return {};
        }
        if (k_Child.m_Parametric)
        {
            return {0, true};
        }
        if (AbsWide(k_Child.m_Value) > k_MaxMag)
        {
            RecordThreadStop(source, "E0501", "const generic argument overflow", e.m_Span);
            return {};
        }
        return {-k_Child.m_Value, false};
    }
    else if (e.m_Kind == Expr::Kind::Binary &&
             (e.m_Text == "+" || e.m_Text == "-" || e.m_Text == "*" || e.m_Text == "/") && e.m_Args.size() >= 2 &&
             e.m_Args[0] && e.m_Args[1])
    {
        const std::string_view k_Op = e.m_Text;
        const ConstArgFold k_A = FoldConstArgNode(program, unit, *e.m_Args[0], locals, source);
        if (HasThreadBail())
        {
            return {};
        }
        const ConstArgFold k_B = FoldConstArgNode(program, unit, *e.m_Args[1], locals, source);
        if (HasThreadBail())
        {
            return {};
        }
        if (k_A.m_Parametric || k_B.m_Parametric)
        {
            return {0, true};
        }
        if (AbsWide(k_A.m_Value) > k_MaxMag || AbsWide(k_B.m_Value) > k_MaxMag)
        {
            RecordThreadStop(source, "E0501", "const generic argument overflow", e.m_Span);
            return {};
        }
        if (k_Op == "+")
        {
            return {k_A.m_Value + k_B.m_Value, false};
        }
        if (k_Op == "-")
        {
            return {k_A.m_Value - k_B.m_Value, false};
        }
        if (k_Op == "*")
        {
            const UnsignedWide k_Ab = AbsWide(k_B.m_Value);
            if (k_Ab != 0 && AbsWide(k_A.m_Value) > k_MaxMag / k_Ab)
            {
                RecordThreadStop(source, "E0501", "const generic argument overflow", e.m_Span);
                return {};
            }
            return {k_A.m_Value * k_B.m_Value, false};
        }
        if (k_B.m_Value == 0)
        {
            RecordThreadStop(source, "E0501", "const generic argument division by zero", e.m_Span);
            return {};
        }
        return {k_A.m_Value / k_B.m_Value, false};
    }
    const LengthFold k_Fallback = FoldLengthNode(program, unit, e, locals);
    return {k_Fallback.m_Value, k_Fallback.m_Expr != nullptr};
}
} // namespace

auto ConstArgRangeCheck(Source& source, const GenericParam& param, const std::string& owner, Wide value, Span span)
    -> Type
{
    const Type& want = *param.m_ConstType;
    using Bits = Agni::UnsignedWide;
    const auto k_Bits = static_cast<unsigned>(want.Bits());
    const Wide k_Low = want.SignedInt() ? -static_cast<Wide>(Bits{1} << (k_Bits - 1)) : Wide{0};
    const Wide k_High = want.SignedInt() ? static_cast<Wide>((Bits{1} << (k_Bits - 1)) - 1)
                                         : static_cast<Wide>((Bits{1} << k_Bits) - 1);
    if (value < k_Low || value > k_High)
    {
        RecordThreadStop(source, "E0102",
                         "const argument " + ConstArgumentText(value) + " is out of range for '" + param.m_Name + ": " +
                             want.m_Name + "' of '" + owner + "'",
                         span);
        return Type{};
    }
    return Type{ConstArgumentText(value)};
}
// D484: the argument for `const N: usize`: an integer literal (optionally `-`),
// folded like an array length and range-checked against N's type, an integer
// const item (`CAP`, `mod::CAP`), or an enclosing const parameter (`Buf<T,
// N>`). A type there is E0102.
auto ConstTypeArgument(Program& program, Unit& unit, const GenericParam& param, const std::string& owner,
                       const TypeArgument& written, const LocalNames* locals) -> Type
{
    Source* sourcePtr = ActiveUnitSource(unit);
    if (!sourcePtr)
    {
        return Type{};
    }
    auto& source = *sourcePtr;
    if (!written.m_Value)
    {
        const auto& t = written.m_Type;
        if (t.m_Form == Type::Form::Named && !t.m_Args)
        {
            if (const auto* enclosing = ConstParameter(program, t.m_Name.Str()))
            {
                if (enclosing->m_ConstType->m_Name != param.m_ConstType->m_Name)
                {
                    RecordThreadStop(source, "E0102",
                                     "const parameter '" + param.m_Name + "' of '" + owner + "' has type " +
                                         param.m_ConstType->m_Name + ", got '" + enclosing->m_Name + "' of type " +
                                         enclosing->m_ConstType->m_Name,
                                     written.m_Span);
                    return Type{};
                }
                return enclosing->m_Type;
            }
            const auto k_Found = FindCheckedIntConstant(program, unit, t.m_Name.Str(), written.m_Span, locals,
                                                        "const generic argument", false);
            if (HasThreadBail())
            {
                return Type{};
            }
            if (k_Found)
            {
                return ConstArgRangeCheck(source, param, owner, *k_Found, written.m_Span);
            }
        }
        RecordThreadStop(source, "E0102",
                         "const parameter '" + param.m_Name + "' of '" + owner +
                             "' takes an integer constant, not a type",
                         written.m_Span);
        return Type{};
    }
    const Expr& e = *written.m_Value;
    ConstArgFold folded;
    {
        const PlaceholderScope k_PlaceholderScope;
        folded = FoldConstArgNode(program, unit, e, locals, source);
    }
    if (HasThreadBail())
    {
        return Type{};
    }
    if (folded.m_Parametric)
    {
        RecordThreadStop(source, "E0901",
                         "const generic arguments cannot compute arithmetic on enclosing const "
                         "parameters yet; pass the const parameter directly",
                         written.m_Span);
        return Type{};
    }
    return ConstArgRangeCheck(source, param, owner, folded.m_Value, written.m_Span);
}

} // namespace Agni
