#pragma once

#include "model/Ast.hpp"

namespace Agni {

// Is there a const for loop requiring expansion in this statement tree?
bool ContainsConstFor(const Stmt& st);

}  // namespace Agni
