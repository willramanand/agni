#pragma once

#include <vector>

namespace Agni {

struct Diagnostic;
struct Program;
struct Unit;

void check_callable_hygiene_unit(const Program& program, const Unit& unit,
                                 std::vector<Diagnostic>& out);

} // namespace Agni
