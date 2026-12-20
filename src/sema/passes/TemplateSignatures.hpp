#pragma once

#include "sema/passes/DeclarationRecovery.hpp"

namespace Agni
{

class PhaseUnits;
struct Program;
struct Unit;
void ResolveTemplateBounds(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery);
[[nodiscard]]
auto ResolveModuleAliases(Program& program, Unit& unit) -> SemaBailKind;

} // namespace Agni
