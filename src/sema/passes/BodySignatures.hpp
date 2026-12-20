#pragma once

namespace Agni {

struct Program;
struct Unit;
class DeclarationRecovery;

// Validate resolved signature storage and result charges once per unit,
// before entering a summary or running its bodies.
void CheckBodySignatures(Program& program, Unit& unit,
                         DeclarationRecovery& recovery);

}  // namespace Agni
