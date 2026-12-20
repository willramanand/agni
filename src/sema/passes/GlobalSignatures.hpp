#pragma once

#include <cstddef>

namespace crux
{

struct Program;
struct Unit;
class BodySymbols;
class DeclarationRecovery;
class CSymbolTable;
void ResolveGlobalSignatures(Program& program, Unit& unit, size_t index, DeclarationRecovery& recovery,
                             CSymbolTable& cSymbols, BodySymbols& symbols);
// Bind an imported static only once its defining unit has resolved its type.
void BindImportedStatics(const Program& program, const Unit& unit, BodySymbols& symbols);

} // namespace crux
