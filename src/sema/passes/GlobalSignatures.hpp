#pragma once

#include <cstddef>

#include "sema/passes/DeclarationRecovery.hpp"

namespace Agni
{

struct Program;
struct Unit;
class BodySymbols;
class CSymbolTable;
void ResolveGlobalSignatures(Program& program, Unit& unit, size_t index, DeclarationRecovery& recovery,
                             CSymbolTable& cSymbols, BodySymbols& symbols);
// Bind an imported static only once its defining unit has resolved its type.
auto BindImportedStatics(const Program& program, const Unit& unit, BodySymbols& symbols) -> SemaBailKind;

} // namespace Agni
