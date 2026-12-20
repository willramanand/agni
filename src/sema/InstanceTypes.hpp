#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "model/Type.hpp"

namespace Agni
{

struct Program;
struct Structure;
// R4c c5 (D473): the concrete struct / enum instance for a parametric shape
// (`Pair<T, u8>`) with its arguments mapped by `substitute`
// (codegen/instances.cpp); made on first need.
auto SubstituteInstanceType(Program& program, const Type& parametric,
                            const std::function<Type(const Type&)>& substitute) -> Type;
// R9 s5: the instance of a generic async fn's operation template `op` for
// concrete `args`.
auto OperationInstanceType(Program& program, const Structure& op, const std::vector<Type>& args) -> Type;
// R8.1: the result enum for a substituted `T fails E` in a generic instance
// (made on demand).
auto InstanceResultShape(Program& program, size_t unit, const Type& result) -> Type;
// H4.2: E0860 text when `type` is an Atomic<T> instance with no lock-free T,
// else empty (the clone pass checks instances made by substitution, which have
// no use site).
auto AtomicInstanceLockFree(const Program& program, const Type& type) -> std::string;
auto ByteCastInstanceError(const Program& program, const std::string& name, const Type& from, const Type& to)
    -> std::string;

} // namespace Agni
