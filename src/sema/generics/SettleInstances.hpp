#pragma once

namespace Agni
{

struct Program;
struct Structure;
auto StructureHasNoPadding(const Program& program, const Structure& structure) -> bool;
// The outermost substitution measures a whole group. Poison incomplete
// declarations on failure so subsequent uses never observe partial fields.
void SettlePendingInstances(Program& program);
void DiscardPendingInstances(Program& program);

} // namespace Agni
