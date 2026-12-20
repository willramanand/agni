#ifndef AGNI_SRC_PARTITION_INSTANCE_WALK_H_
#define AGNI_SRC_PARTITION_INSTANCE_WALK_H_

#include "model/Arena.hpp"
#include "model/Ast.hpp"

namespace Agni {

template <class F>
void WalkExpr(const Expr& e, F& visit);
template <class F>
void WalkStmt(const Stmt& s, F& visit) {
  // A visitor that also takes statements sees each one (declared types: `let x:
  // T`).
  if constexpr (requires { visit(s); }) {
    visit(s);
  }
  for (const E* e : {&s.expr, &s.condition, &s.place}) {
    if (*e) {
      WalkExpr(**e, visit);
    }
  }
  for (const auto& child : s.statements) {
    WalkStmt(*child, visit);
  }
  for (const S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
    if (*child) {
      WalkStmt(**child, visit);
    }
  }
}
template <class F>
void WalkExpr(const Expr& e, F& visit) {
  visit(e);
  for (const auto& a : e.args) {
    WalkExpr(*a, visit);
  }
  for (const auto& arm : e.arms) {
    for (const auto& v : arm->values) {
      if (v.low) {
        WalkExpr(*v.low, visit);
      }
      if (v.high) {
        WalkExpr(*v.high, visit);
      }
    }
    if (arm->guard) {
      WalkExpr(*arm->guard, visit);
    }
    if (arm->expr) {
      WalkExpr(*arm->expr, visit);
    }
    if (arm->body) {
      WalkStmt(*arm->body, visit);
    }
  }
}

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_INSTANCE_WALK_H_
