#pragma once

#include <optional>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/WideConstant.hpp"

namespace Agni
{

struct Program;
struct Source;
struct Type;

// A null report checks candidate payloads without emitting a diagnostic.
// Both paths use the destination's exact conversion and rounding rules.
auto IntegerLiteralValue(const Expr& e, const Type& t, bool negative, Source* report) -> std::optional<Wide>;
auto FloatingLiteralValue(const Program& program, const Expr& e, const Type& target, Source* report)
    -> std::optional<double>;

// An untyped number literal anywhere under `e` (a cast is not looked into: it
// types its operand; a match is treated as holding one).

auto HasUntypedNumber(const E& e) -> bool;

inline auto IsFloatingLiteral(const E& e) -> bool
{
    return e->m_Kind == Expr::Kind::Float || (e->m_Kind == Expr::Kind::Unary && IsFloatingLiteral(e->m_Args[0]));
}

// True when every value leaf of `e` is an untyped integer literal (ignoring
// RHS shift counts of `<<` / `>>`, which do not fix the shifted value's type).
inline auto IsUntypedNumericExpr(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Integer)
    {
        return e.m_Literal == Expr::Literal::Number;
    }
    if (e.m_Kind == Expr::Kind::Unary)
    {
        return (e.m_Text == "~" || e.m_Text == "-" || e.m_Text == "-%") && e.m_Args.size() == 1 && e.m_Args[0] &&
               IsUntypedNumericExpr(*e.m_Args[0]);
    }
    if (e.m_Kind == Expr::Kind::Binary && e.m_Args.size() == 2 && e.m_Args[0] && e.m_Args[1])
    {
        if (e.m_Text == "<<" || e.m_Text == ">>")
        {
            return IsUntypedNumericExpr(*e.m_Args[0]);
        }
        if (e.m_Text == "+" || e.m_Text == "-" || e.m_Text == "*" || e.m_Text == "/" || e.m_Text == "%" ||
            e.m_Text == "+%" || e.m_Text == "-%" || e.m_Text == "*%" || e.m_Text == "&" || e.m_Text == "|" ||
            e.m_Text == "^")
        {
            return IsUntypedNumericExpr(*e.m_Args[0]) && IsUntypedNumericExpr(*e.m_Args[1]);
        }
    }
    return false;
}

} // namespace Agni
