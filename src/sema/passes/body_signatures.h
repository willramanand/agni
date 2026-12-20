#ifndef AGNI_SRC_SEMA_PASSES_BODY_SIGNATURES_H_
#define AGNI_SRC_SEMA_PASSES_BODY_SIGNATURES_H_

namespace Agni {

struct Program;
struct Unit;
class DeclarationRecovery;

// Validate resolved signature storage and result charges once per unit,
// before entering a summary or running its bodies.
void CheckBodySignatures(Program& program, Unit& unit,
                         DeclarationRecovery& recovery);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_PASSES_BODY_SIGNATURES_H_
