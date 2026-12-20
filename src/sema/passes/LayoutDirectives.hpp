#pragma once

namespace crux
{

class PhaseUnits;
class DeclarationRecovery;
struct Program;
struct Field;
struct Structure;
struct Source;
void ResolveLayoutDirectives(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery);
void CheckBitfield(Source& source, const Structure& structure, const Field& field);

} // namespace crux
