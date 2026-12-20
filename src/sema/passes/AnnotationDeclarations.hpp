#pragma once

namespace Agni {

struct Program;
class PhaseUnits;
class DeclarationRecovery;

// Record allowed targets before validating the annotation type. A declaration
// already poisoned by an earlier phase must not register targets.
void CheckAnnotationDeclarations(Program& program, const PhaseUnits& units,
                                 DeclarationRecovery& recovery);

}  // namespace Agni
