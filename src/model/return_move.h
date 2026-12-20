#ifndef AGNI_SRC_MODEL_RETURN_MOVE_H_
#define AGNI_SRC_MODEL_RETURN_MOVE_H_

#include "model/ast.h"
#include "model/type.h"

namespace Agni {

inline bool is_owned_interface_type(const Type& t) {
  return t.form == Type::Owner && t.element &&
         t.element->form == Type::Interface;
}

inline bool return_move_place(const Expr& e) {
  const Expr* root = &e;
  while (root->kind == Expr::Member) {
    if (root->args.empty() || !root->args[0]) {
      return false;
    }
    root = root->args[0].get();
    if (root->type.reference() || root->type.form == Type::Owner) {
      return false;
    }
  }
  return root->kind == Expr::Name && root->symbol >= 0 &&
         root->link_name.Empty();
}

template <typename ExprPtr, typename Fn>
inline void visit_return_move_targets(ExprPtr& e, Fn&& fn) {
  if (!e) {
    return;
  }
  if (e->kind == Expr::Match) {
    for (auto& arm : e->arms) {
      if (arm && arm->expr) {
        visit_return_move_targets(arm->expr, fn);
      }
    }
    return;
  }
  const bool interface_cast =
      e->kind == Expr::Cast &&
      (e->type.interface_reference() || is_owned_interface_type(e->type));
  if (e->kind == Expr::Present || interface_cast ||
      (e->kind == Expr::Variant && e->result_constructor) ||
      (e->kind == Expr::Try && e->text == "$return")) {
    if (!e->args.empty()) {
      visit_return_move_targets(e->args[0], fn);
    }
    return;
  }
  fn(e);
}

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_RETURN_MOVE_H_
