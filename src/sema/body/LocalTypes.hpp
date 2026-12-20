#pragma once

#include "sema/types/Resolve.hpp"
#include "source/Span.hpp"

namespace Agni {

class BindingScopes;
struct Program;
struct Unit;
struct Type;
// Valid for the synchronous resolution of the current expression.
LocalNames LocalBindingNames(const BindingScopes& scopes);
Type ResolveLocalType(Program& program, Unit& unit, const BindingScopes& scopes,
                      const Type& type, Span span);

}  // namespace Agni
