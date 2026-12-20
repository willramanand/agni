#ifndef AGNI_SRC_SEMA_GENERICS_SELF_TYPES_H_
#define AGNI_SRC_SEMA_GENERICS_SELF_TYPES_H_

#include <string>

#include "source/Span.hpp"

namespace Agni {

struct Function;
struct GenericParam;
struct Interface;
struct Program;
struct Type;
struct Unit;

bool SpellsSelf(const Type& type);
Type ResolveSelfArgs(Program& program, Unit& unit, const Interface* interface,
                     const Type& want, const Type& self, Span span);
bool AsyncRequirementBorrows(Program& program, Unit* owner,
                             const Interface& interface,
                             const Function& requirement);
void AppendAsyncOpProjections(Program& program, GenericParam& owner_param,
                              const Type& self_type, Unit* owner,
                              const Interface& interface, Span span,
                              const std::string& prefix);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_SELF_TYPES_H_
