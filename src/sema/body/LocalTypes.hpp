#pragma once

#include "sema/types/Resolve.hpp"
#include "source/Span.hpp"

namespace Agni
{

class BindingScopes;
struct Program;
struct Unit;
struct Type;
// Valid for the synchronous resolution of the current expression.
auto LocalBindingNames(const BindingScopes& scopes) -> LocalNames;
auto ResolveLocalType(Program& program, Unit& unit, const BindingScopes& scopes, const Type& type, Span span) -> Type;

} // namespace Agni
