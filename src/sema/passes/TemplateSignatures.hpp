#pragma once

#include "sema/passes/declaration_recovery.h"

namespace crux
{

class PhaseUnits;
struct Program;
struct Unit;
void ResolveTemplateBounds(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery);
[[nodiscard]]
auto ResolveModuleAliases(Program& program, Unit& unit) -> SemaBailKind;

} // namespace crux
