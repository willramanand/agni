#ifndef AGNI_SRC_SEMA_TYPES_RESOLVE_H_
#define AGNI_SRC_SEMA_TYPES_RESOLVE_H_

#include <functional>
#include <string>

#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Unit;
struct Type;
// Answers whether a plain name is a local binding where a type is resolved
// inside a body.
using LocalNames = std::function<bool(const std::string&)>;
Type ResolveType(Program& program, Unit& unit, const Type& type, Span span,
                 const LocalNames* locals = nullptr);

// Include the original alias spelling in top-level type diagnostics.
std::string DisplayWithAlias(const Program& program, const Type& type);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_TYPES_RESOLVE_H_
