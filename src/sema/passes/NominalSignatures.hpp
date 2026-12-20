#pragma once

namespace Agni
{

class PhaseUnits;
class DeclarationRecovery;
struct Program;
void ResolveNominalSignatures(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery);

} // namespace Agni
