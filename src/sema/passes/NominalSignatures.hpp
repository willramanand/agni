#pragma once

namespace crux
{

class PhaseUnits;
class DeclarationRecovery;
struct Program;
void ResolveNominalSignatures(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery);

} // namespace crux
