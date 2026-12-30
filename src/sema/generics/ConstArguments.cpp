#include "sema/generics/ConstArguments.hpp"

#include <string>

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

auto ConstArgRangeCheck(Source& source, const GenericParam& param, const std::string& owner, Wide value, Span span)
    -> Type
{
    const Type& want = *param.m_ConstType;
    using Bits = unsigned _BitInt(256);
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
    const bool k_Negative = e.m_Kind == Expr::Kind::Unary && e.m_Text == "-";
    LengthFold folded;
    {
        const PlaceholderScope k_PlaceholderScope;
        folded = FoldLengthNode(program, unit, k_Negative ? *e.m_Args[0] : e, locals);
    }
    if (HasThreadBail())
    {
        return Type{};
    }
    if (folded.m_Expr)
    {
        RecordThreadStop(source, "E0901",
                         "const generic arguments cannot compute arithmetic on enclosing const "
                         "parameters yet; pass the const parameter directly",
                         written.m_Span);
        return Type{};
    }
    const Wide k_Value = k_Negative ? -folded.m_Value : folded.m_Value;
    return ConstArgRangeCheck(source, param, owner, k_Value, written.m_Span);
}

} // namespace Agni
