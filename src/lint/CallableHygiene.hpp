#pragma once

#include <vector>

namespace Agni
{

struct Diagnostic;
struct Program;
struct Unit;

void CheckCallableHygieneUnit(const Program& program, const Unit& unit, std::vector<Diagnostic>& out);

} // namespace Agni
