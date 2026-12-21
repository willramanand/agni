#include "sema/inference/NumericPolicy.hpp"

#include <optional>
#include <string>
#include <string_view>

#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/body/NumericLiterals.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

auto DefaultIntType() -> Type
{
    return Type{"i32"};
}

auto DefaultFloatType() -> Type
{
    return Type{"f64"};
}

auto DefaultNumericType(NumericCategory category) -> Type
{
    switch (category)
    {
    case NumericCategory::Integer:
        return DefaultIntType();
    case NumericCategory::Float:
        return DefaultFloatType();
    }
    return DefaultIntType();
}

auto LiteralCategory(const Expr& e) -> std::optional<NumericCategory>
{
    if (e.m_Kind == Expr::Kind::Float)
    {
        return NumericCategory::Float;
    }
    if (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Number)
    {
        return NumericCategory::Integer;
    }
    if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "-" && !e.m_Args.empty() && e.m_Args[0])
    {
        return LiteralCategory(*e.m_Args[0]);
    }
    return std::nullopt;
}

auto CheckLiteralFits(const Program& program, const Expr& e, const Type& target, bool negative, Source* report) -> bool
{
    const Expr* leaf = &e;
    bool neg = negative;
    while (leaf->m_Kind == Expr::Kind::Unary)
    {
        if (leaf->m_Text != "-" || leaf->m_Args.empty() || !leaf->m_Args[0])
        {
            return false;
        }
        neg = !neg;
        leaf = leaf->m_Args[0].Get();
    }
    const bool k_IsNumberInt = leaf->m_Kind == Expr::Kind::Integer && leaf->m_Literal == Expr::Literal::Number;
    if (!k_IsNumberInt && leaf->m_Kind != Expr::Kind::Float)
    {
        return false;
    }
    if (target.Floating())
    {
        return FloatingLiteralValue(program, *leaf, target, report).has_value();
    }
    if (target.Integer())
    {
        if (!k_IsNumberInt)
        {
            return false;
        }
        return IntegerLiteralValue(*leaf, target, neg, report).has_value();
    }
    return false;
}

auto FormatNumericRangeDiagnostic(const Program& program, NumericCategory category, const Type& target,
                                  std::string_view literalText) -> std::string
{
    const std::string k_TypeName = DisplayDiagnosticType(program, target);
    switch (category)
    {
    case NumericCategory::Integer:
        if (!literalText.empty())
        {
            return "integer literal '" + std::string(literalText) + "' is outside the range of " + k_TypeName;
        }
        return "integer literal is outside the range of " + k_TypeName;
    case NumericCategory::Float:
        if (!literalText.empty())
        {
            return "floating literal '" + std::string(literalText) + "' is out of range for " + k_TypeName;
        }
        return "floating literal is out of range for " + k_TypeName;
    }
    return "numeric literal is outside the range of " + k_TypeName;
}

} // namespace Agni
