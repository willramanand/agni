#ifndef AGNI_SRC_SEMA_PASSES_LAYOUTS_H_
#define AGNI_SRC_SEMA_PASSES_LAYOUTS_H_

namespace crux {

struct Program;
struct Unit;
struct WorkerLayouts;
class PhaseUnits;
class DeclarationRecovery;

// Measure nominal declarations in dependency order, then validate their GPU
// representation and measure the instances produced by signatures.
void CheckLayouts(Program& program, const PhaseUnits& units,
                  DeclarationRecovery& recovery, WorkerLayouts* worker);

// Newly synthesized result shapes become visible at each body boundary.
void CheckResultLayouts(Program& program, Unit& unit, WorkerLayouts* worker);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_LAYOUTS_H_
