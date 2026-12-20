#pragma once

namespace crux
{

class PhaseUnits;
class DeclarationRecovery;
struct Program;
struct Unit;
void ResolveTemplateBounds(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery);
void ResolveModuleAliases(Program& program, Unit& unit);

} // namespace crux
