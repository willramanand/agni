#ifndef AGNI_SRC_SEMA_PASSES_PREPARE_H_
#define AGNI_SRC_SEMA_PASSES_PREPARE_H_

namespace crux {

struct Program;
class PhaseUnits;

// Initialize nominal tables, type interning and budgets for the selected check.
void PrepareCheck(Program& program, const PhaseUnits& units);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_PREPARE_H_
