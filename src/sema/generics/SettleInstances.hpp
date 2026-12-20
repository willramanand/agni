#pragma once

namespace Agni {

struct Program;
struct Structure;
bool StructureHasNoPadding(const Program& program, const Structure& structure);
// The outermost substitution measures a whole group. Poison incomplete
// declarations on failure so subsequent uses never observe partial fields.
void SettlePendingInstances(Program& program);
void DiscardPendingInstances(Program& program);

}  // namespace Agni
