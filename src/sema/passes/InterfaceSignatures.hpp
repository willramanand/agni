#pragma once

namespace Agni
{

class PhaseUnits;
class DeclarationRecovery;
struct Program;
class RequirementMatcher;
void ResolveInterfaceSignatures(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery,
                                RequirementMatcher& requirements);

} // namespace Agni
