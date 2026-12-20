#pragma once

#include "model/Ast.hpp"

namespace Agni {

S clone_editor_body(const Stmt& body);
E clone_ast_expr(const Expr& e);
S clone_ast_stmt(const Stmt& s);

}  // namespace Agni
