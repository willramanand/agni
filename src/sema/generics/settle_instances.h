#ifndef AGNI_SRC_SEMA_GENERICS_SETTLE_INSTANCES_H_
#define AGNI_SRC_SEMA_GENERICS_SETTLE_INSTANCES_H_

namespace crux {

struct Program;
struct Structure;
bool StructureHasNoPadding(const Program& program, const Structure& structure);
// The outermost substitution measures a whole group. Poison incomplete
// declarations on failure so subsequent uses never observe partial fields.
void SettlePendingInstances(Program& program);
void DiscardPendingInstances(Program& program);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_GENERICS_SETTLE_INSTANCES_H_
