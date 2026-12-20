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
auto IntegerLiteralValue(const Expr& e, const Type& target, bool negative, Source* report) -> std::optional<Wide>;
auto FloatingLiteralValue(const Program& program, const Expr& e, const Type& target, Source* report)
    -> std::optional<double>;

// An untyped number literal anywhere under `e` (a cast is not looked into: it
// types its operand; a match is treated as holding one).

auto HasUntypedNumber(const E& e) -> bool;

inline auto IsFloatingLiteral(const E& e) -> bool
{
    return e->m_Kind == Expr::Kind::Float || (e->m_Kind == Expr::Kind::Unary && IsFloatingLiteral(e->m_Args[0]));
}

} // namespace Agni
