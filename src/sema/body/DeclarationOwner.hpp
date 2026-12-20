#pragma once

namespace Agni
{

struct Program;
struct Unit;
struct Function;
struct Constant;

// Consult the active declaration index for functions. The unindexed path
// requires the exact declaration in its module's storage, never just its name.
auto FindDeclarationOwner(const Program& program, const Function& declaration) -> const Unit*;
auto FindDeclarationOwner(const Program& program, const Constant& declaration) -> const Unit*;

} // namespace Agni
