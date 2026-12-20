#pragma once

#include <string>
#include <vector>

namespace Agni
{

struct Program;
struct Unit;
struct Module;
struct Type;
struct TypeAlias;

void ResolveAlias(Program& program, Unit& owner, TypeAlias& alias);
auto ExpandGenericAlias(Program& program, Unit& owner, const TypeAlias& alias, std::vector<Type> args, const Type& use)
    -> Type;
// Find the alias named by a path without resolving its target or reporting.
// Set any to admit non-generic aliases too.
auto FindGenericAlias(Program& program, Unit& unit, const std::string& name, Module** owner, bool any = false)
    -> TypeAlias*;

} // namespace Agni
