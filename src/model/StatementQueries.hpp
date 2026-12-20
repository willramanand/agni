#pragma once

#include "model/Ast.hpp"

namespace Agni
{

// Is there a const for loop requiring expansion in this statement tree?
auto ContainsConstFor(const Stmt& st) -> bool;

} // namespace Agni
