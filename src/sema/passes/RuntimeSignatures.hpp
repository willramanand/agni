#pragma once

#include "language/LangItems.hpp"
#include "sema/passes/DeclarationRecovery.hpp"

namespace Agni
{

struct Program;
struct Function;
struct Unit;
[[nodiscard]]
auto ResolveRuntimeSignature(const Program& program, const Unit& unit, Function& f,
                             ContractRole contract) -> SemaBailKind;
// Validate entry callbacks after every spawn method in the module has a
// signature.
[[nodiscard]]
auto CheckScopeEntries(const Program& program, const Unit& unit) -> SemaBailKind;

} // namespace Agni
