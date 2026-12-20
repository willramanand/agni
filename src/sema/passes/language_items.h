#ifndef AGNI_SRC_SEMA_PASSES_LANGUAGE_ITEMS_H_
#define AGNI_SRC_SEMA_PASSES_LANGUAGE_ITEMS_H_

namespace crux {

struct Program;
class DeclarationRecovery;
// Before checking any unit, bind every role to this program's declarations.
// Hydrated and unchanged dependencies participate even in a root-only check.
void BindLanguageItems(Program& program, DeclarationRecovery& recovery);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_LANGUAGE_ITEMS_H_
