#ifndef AGNI_SRC_MODEL_CLONE_H_
#define AGNI_SRC_MODEL_CLONE_H_

#include "model/ast.h"

namespace crux {

S clone_editor_body(const Stmt& body);
E clone_ast_expr(const Expr& e);
S clone_ast_stmt(const Stmt& s);

}  // namespace crux

#endif  // AGNI_SRC_MODEL_CLONE_H_
