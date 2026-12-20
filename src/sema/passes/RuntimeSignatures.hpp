#pragma once

#include "language/lang_items.h"

namespace crux
{

struct Program;
struct Function;
struct Unit;
void ResolveRuntimeSignature(const Program& program, const Unit& unit, Function& f, ContractRole contract);
// Validate entry callbacks after every spawn method in the module has a
// signature.
void CheckScopeEntries(const Program& program, const Unit& unit);

} // namespace crux
