#ifndef AGNI_SRC_SEMA_INSTANCE_TYPES_H_
#define AGNI_SRC_SEMA_INSTANCE_TYPES_H_

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "model/Type.hpp"

namespace Agni {

struct Program;
struct Structure;
// R4c c5 (D473): the concrete struct / enum instance for a parametric shape
// (`Pair<T, u8>`) with its arguments mapped by `substitute`
// (codegen/instances.cpp); made on first need.
Type substitute_instance_type(
    Program& program, const Type& parametric,
    const std::function<Type(const Type&)>& substitute);
// R9 s5: the instance of a generic async fn's operation template `op` for
// concrete `args`.
Type operation_instance_type(Program& program, const Structure& op,
                             const std::vector<Type>& args);
// R8.1: the result enum for a substituted `T fails E` in a generic instance
// (made on demand).
Type instance_result_shape(Program& program, size_t unit, const Type& result);
// H4.2: E0860 text when `type` is an Atomic<T> instance with no lock-free T,
// else empty (the clone pass checks instances made by substitution, which have
// no use site).
std::string atomic_instance_lock_free(const Program& program, const Type& type);
std::string byte_cast_instance_error(const Program& program,
                                     const std::string& name, const Type& from,
                                     const Type& to);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_INSTANCE_TYPES_H_
