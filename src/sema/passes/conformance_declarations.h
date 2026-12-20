#ifndef AGNI_SRC_SEMA_PASSES_CONFORMANCE_DECLARATIONS_H_
#define AGNI_SRC_SEMA_PASSES_CONFORMANCE_DECLARATIONS_H_

#include "sema/passes/declaration_recovery.h"

namespace Agni {

struct Program;
struct Unit;
// Reject explicit owner arguments before binding any conformance methods.
[[nodiscard]] SemaBailKind RejectExplicitOwnerArgs(Program& program, Unit& unit);
// Associate method and type definitions with statement records, preserving
// statement order and accounting for qualified methods before unqualified ones.
void BindConformanceStatements(Program& program, Unit& unit,
                               DeclarationRecovery& recovery);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_PASSES_CONFORMANCE_DECLARATIONS_H_
