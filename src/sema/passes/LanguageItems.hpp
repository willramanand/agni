#pragma once

namespace Agni {

struct Program;
class DeclarationRecovery;
// Before checking any unit, bind every role to this program's declarations.
// Hydrated and unchanged dependencies participate even in a root-only check.
void BindLanguageItems(Program& program, DeclarationRecovery& recovery);

}  // namespace Agni
