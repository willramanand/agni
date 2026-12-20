#pragma once

namespace Agni {

struct Program;
class PhaseUnits;

// Initialize nominal tables, type interning and budgets for the selected check.
void PrepareCheck(Program& program, const PhaseUnits& units);

}  // namespace Agni
