#ifndef AGNI_SRC_SEMA_TYPES_TEMPLATE_RESOLUTION_H_
#define AGNI_SRC_SEMA_TYPES_TEMPLATE_RESOLUTION_H_

#include <string>
#include <utility>

#include "sema/types/resolve.h"
#include "source/Span.hpp"

namespace Agni {

struct Enumeration;
struct Module;
struct Program;
struct Structure;
struct Type;
struct Unit;

// Non-diagnostic lookup. A structure or enumeration result borrows from the
// program. The selected module is returned through owner.
std::pair<Structure*, Enumeration*> FindTemplate(Program& program, Unit& unit,
                                                 const std::string& name,
                                                 Module** owner);
// Resolve a type with a written argument list against a nominal or alias
// template.
Type ResolveTemplateType(Program& program, Unit& unit, const Type& type,
                         Span span, const LocalNames* locals);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_TYPES_TEMPLATE_RESOLUTION_H_
