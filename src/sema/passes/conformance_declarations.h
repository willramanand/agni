#ifndef AGNI_SRC_SEMA_PASSES_CONFORMANCE_DECLARATIONS_H_
#define AGNI_SRC_SEMA_PASSES_CONFORMANCE_DECLARATIONS_H_

namespace crux {

struct Program;
struct Unit;
class DeclarationRecovery;
// Reject explicit owner arguments before binding any conformance methods.
void RejectExplicitOwnerArgs(Program& program, Unit& unit);
// Associate method and type definitions with statement records, preserving
// statement order and accounting for qualified methods before unqualified ones.
void BindConformanceStatements(Program& program, Unit& unit,
                               DeclarationRecovery& recovery);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_CONFORMANCE_DECLARATIONS_H_
