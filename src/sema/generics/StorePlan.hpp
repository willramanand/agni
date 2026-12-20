#pragma once

#include "model/StorePlan.hpp"

namespace Agni
{

struct Function;
struct Program;
struct Type;

// A callable bound reserves slot zero for its closure argument.
[[nodiscard]]
auto BuildStorePlan(const Program& program, const Function& f, const Type* bound = nullptr) -> StorePlan;

} // namespace Agni
