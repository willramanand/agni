#pragma once

namespace crux
{

class PhaseUnits;
class DeclarationRecovery;
struct Program;
class RequirementMatcher;
void ResolveInterfaceSignatures(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery,
                                RequirementMatcher& requirements);

} // namespace crux
