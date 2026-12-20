#pragma once

#include <vector>

namespace crux {

struct Diagnostic;
struct Program;
struct Unit;

void check_callable_hygiene_unit(const Program& program, const Unit& unit,
                                 std::vector<Diagnostic>& out);

} // namespace crux
