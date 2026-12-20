#pragma once

#include <unordered_set>

#include "model/Function.hpp"
#include "model/Program.hpp"

namespace Agni {

// Generic calls whose parameter substitution can grow on recursion.
std::unordered_set<const Function*> ExpandingGenerics(const Program& program);

}  // namespace Agni
