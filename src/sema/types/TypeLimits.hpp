#pragma once

#include <cstddef>
#include <string>

namespace Agni
{

struct Program;
// Total distinct name bytes charged to this check and earlier root checks.
auto TypeNamesSpent(const Program& program) -> size_t;
auto TypeNestingMessage() -> std::string;

} // namespace Agni
