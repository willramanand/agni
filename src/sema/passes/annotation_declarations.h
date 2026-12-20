#ifndef AGNI_SRC_SEMA_PASSES_ANNOTATION_DECLARATIONS_H_
#define AGNI_SRC_SEMA_PASSES_ANNOTATION_DECLARATIONS_H_

namespace crux {

struct Program;
class PhaseUnits;
class DeclarationRecovery;

// Record allowed targets before validating the annotation type. A declaration
// already poisoned by an earlier phase must not register targets.
void CheckAnnotationDeclarations(Program& program, const PhaseUnits& units,
                                 DeclarationRecovery& recovery);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_ANNOTATION_DECLARATIONS_H_
