#pragma once

#include "sema/passes/DeclarationRecovery.hpp"

namespace Agni
{

struct Program;
struct Unit;
// Reject explicit owner arguments before binding any conformance methods.
[[nodiscard]]
auto RejectExplicitOwnerArgs(Program& program, Unit& unit) -> SemaBailKind;
// Associate method and type definitions with statement records, preserving
// statement order and accounting for qualified methods before unqualified ones.
void BindConformanceStatements(Program& program, Unit& unit, DeclarationRecovery& recovery);

} // namespace Agni
