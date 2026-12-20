#pragma once

#include "model/Ast.hpp"

namespace Agni
{

auto CloneEditorBody(const Stmt& body) -> S;
auto CloneAstExpr(const Expr& e) -> E;
auto CloneAstStmt(const Stmt& s) -> S;

} // namespace Agni
