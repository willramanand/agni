#ifndef AGNI_SRC_SEMA_GENERICS_BINDINGS_H_
#define AGNI_SRC_SEMA_GENERICS_BINDINGS_H_

#include <cstddef>
#include <optional>
#include <vector>

#include "model/Type.hpp"

namespace Agni {

struct Program;
struct Function;
// A missing entry is an as-yet unbound parameter at its declaration position.
using Bindings = std::vector<std::optional<Type>>;
std::optional<size_t> GenericParameterIndex(const Function& function,
                                            const Type& type);
Type SubstituteGeneric(Program& program, const Function& function,
                       const Type& type, const Bindings& bound);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_BINDINGS_H_
