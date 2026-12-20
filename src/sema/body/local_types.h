#ifndef AGNI_SRC_SEMA_BODY_LOCAL_TYPES_H_
#define AGNI_SRC_SEMA_BODY_LOCAL_TYPES_H_

#include "sema/types/resolve.h"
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

#endif  // AGNI_SRC_SEMA_BODY_LOCAL_TYPES_H_
