#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "model/Type.hpp"

namespace Agni
{

struct Program;
struct Function;
// A missing entry is an as-yet unbound parameter at its declaration position.
using Bindings = std::vector<std::optional<Type>>;
auto GenericParameterIndex(const Function& f, const Type& t) -> std::optional<size_t>;
auto SubstituteGeneric(Program& program, const Function& f, const Type& t, const Bindings& bound) -> Type;

} // namespace Agni
