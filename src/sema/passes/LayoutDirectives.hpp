#pragma once

#include "sema/passes/declaration_recovery.h"

namespace crux
{

class PhaseUnits;
struct Program;
struct Field;
struct Structure;
struct Source;
void ResolveLayoutDirectives(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery);
[[nodiscard]]
auto CheckBitfield(Source& source, const Structure& structure, const Field& field) -> SemaBailKind;

} // namespace crux
