#pragma once

#include "sema/passes/DeclarationRecovery.hpp"

namespace Agni
{

struct Program;
struct Function;
struct Unit;
[[nodiscard]]
auto ResolveDestructor(Program& program, const Unit& unit, Function& f) -> SemaBailKind;
[[nodiscard]]
auto ResolveMethod(Program& program, Unit& unit, Function& f) -> SemaBailKind;

} // namespace Agni
