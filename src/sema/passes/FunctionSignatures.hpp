#pragma once

#include "sema/passes/Declare.hpp"

namespace Agni
{

struct Program;
struct Unit;
class DeclarationRecovery;
// The caller holds the unit visit and arena. Only prepared body units can
// create async operations for default method templates.
void ResolveFunctionSignatures(Program& program, Unit& unit, DeclarationRecovery& recovery,
                               LexicalBinders& lexicalBinders, bool prepareOperations);

} // namespace Agni
