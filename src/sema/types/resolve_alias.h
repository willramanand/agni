#ifndef AGNI_SRC_SEMA_TYPES_RESOLVE_ALIAS_H_
#define AGNI_SRC_SEMA_TYPES_RESOLVE_ALIAS_H_

#include <string>
#include <vector>

namespace crux {

struct Program;
struct Unit;
struct Module;
struct Type;
struct TypeAlias;

void ResolveAlias(Program& program, Unit& owner, TypeAlias& alias);
Type ExpandGenericAlias(Program& program, Unit& owner, const TypeAlias& alias,
                        std::vector<Type> args, const Type& use);
// Find the alias named by a path without resolving its target or reporting.
// Set any to admit non-generic aliases too.
TypeAlias* FindGenericAlias(Program& program, Unit& unit,
                            const std::string& name, Module** owner,
                            bool any = false);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_TYPES_RESOLVE_ALIAS_H_
