#ifndef AGNI_SRC_SEMA_PASSES_ANNOTATION_DECLARATIONS_H_
#define AGNI_SRC_SEMA_PASSES_ANNOTATION_DECLARATIONS_H_

namespace Agni {

struct Program;
class PhaseUnits;
class DeclarationRecovery;

// Record allowed targets before validating the annotation type. A declaration
// already poisoned by an earlier phase must not register targets.
void CheckAnnotationDeclarations(Program& program, const PhaseUnits& units,
                                 DeclarationRecovery& recovery);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_PASSES_ANNOTATION_DECLARATIONS_H_
