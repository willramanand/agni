#pragma once

#include <optional>
#include <set>
#include <string>

#include "ir/Builder.hpp"

namespace Agni
{

struct Program;
struct Type;
// Returns no shape for unsized or unresolved types. The result references
// storage owned by types. The caller supplies its recursion guard.
auto CheckedIrShape(Lowering::IrTypes& types, const Program& program, const Type& t, std::set<std::string>& open)
    -> std::optional<Lowering::IrType>;

} // namespace Agni
