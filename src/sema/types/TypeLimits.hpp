#pragma once

#include <cstddef>
#include <string>

namespace Agni {

struct Program;
// Total distinct name bytes charged to this check and earlier root checks.
size_t TypeNamesSpent(const Program& program);
std::string TypeNestingMessage();

}  // namespace Agni
