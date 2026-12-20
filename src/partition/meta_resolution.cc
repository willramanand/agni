#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir/data_layout.h"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "sema/associated_types.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/Span.hpp"

namespace Agni {

bool Instantiator::StdOpsCall(const Expr& e) const {
  // The checker resolves the method call to a Call node.
  return (e.kind == Expr::Call || e.kind == Expr::MethodCall) &&
         e.link_name.StartsWith("crux_bound$") &&
         program_.operator_role(e.bound_interface) != LangItem::Count;
}

bool Instantiator::ScalarReceiver(const Expr& c) {
  if (c.args.empty()) {
    return false;
  }
  Type type = c.args[0]->type;
  while (type.reference()) {
    type = *type.element;
  }
  return type.form == Type::Named &&
         (type.numeric() || type.name == "bool" || type.character());
}

bool Instantiator::StatementConformance(const Expr& e, const Expr& c) {
  if (!e.bound_arguments) {
    return false;
  }
  Type self = c.args[0]->type;
  while (self.reference()) {
    self = *self.element;
  }
  return std::ranges::any_of(*e.bound_arguments,
                             [&](const Type& a) { return a != self; });
}

E Instantiator::OperandValue(E e) {
  if (e->kind == Expr::Borrow) {
    e = std::move(e->args[0]);
    if (e->kind == Expr::Temporary) {
      e = std::move(e->args[0]);
    }
    return e;
  }
  while (e->type.reference()) {
    auto deref = make_expr();
    deref->kind = Expr::Dereference;
    deref->span = e->span;
    deref->type = *e->type.element;
    deref->is_place = true;
    deref->args.push_back(std::move(e));
    e = std::move(deref);
  }
  return e;
}

E Instantiator::BuiltinOperator(E& call, const std::string& op, bool compare) {
  auto b = make_expr();
  b->span = call->span;
  b->text = op;
  for (auto& a : call->args) {
    b->args.push_back(OperandValue(std::move(a)));
  }
  b->kind = b->args.size() == 1 ? Expr::Unary : Expr::Binary;
  b->type = compare ? Type{"bool"} : b->args[0]->type;
  return b;
}

const Instantiator::MetaScope* Instantiator::FindMetaScope(int symbol) const {
  for (auto it = meta_scopes_.rbegin(); it != meta_scopes_.rend(); ++it) {
    if (it->var_symbol == symbol) {
      return &*it;
    }
  }
  return nullptr;
}

E Instantiator::RewriteMetaVariantCall(const Expr& e, const std::string& method,
                                       const MetaScope& scope) {
  const Variant& var = scope.enumeration->variants[scope.variant_index];
  auto make_bool = [&](bool val) {
    auto b = make_expr();
    b->kind = Expr::Boolean;
    b->span = e.span;
    b->text = val ? "true" : "false";
    b->constant = Wide{val ? 1 : 0};
    b->type = Type{"bool"};
    return b;
  };
  if (method == "Variant.name") {
    auto s = make_expr();
    s->kind = Expr::Integer;
    s->literal = Expr::Literal::Text;
    s->span = e.span;
    s->text = var.name;
    s->type = Substitute(e.type);
    return s;
  }
  if (method == "Variant.tag") {
    auto u = make_expr();
    u->kind = Expr::Integer;
    u->literal = Expr::Literal::Number;
    u->span = e.span;
    u->text = std::to_string(scope.variant_index);
    u->constant = Wide{scope.variant_index};
    u->type = Type{"usize"};
    return u;
  }
  if (method == "Variant.has") {
    const Type ann = Substitute(e.instance_call->args[1]);
    const bool found = std::ranges::any_of(
        var.user_annotations, [&](const UserAnnotation& ua) {
          return ua.resolved_struct == ann.name.str();
        });
    return make_bool(found);
  }
  if (method == "Variant.annotation") {
    const Type ann = Substitute(e.instance_call->args[1]);
    const Type opt_type = Substitute(e.type);
    for (const auto& ua : var.user_annotations) {
      if (ua.resolved_struct == ann.name.str() && ua.evaluated) {
        auto p = make_expr();
        p->kind = Expr::Present;
        p->span = e.span;
        p->type = opt_type;
        p->args.push_back(clone_constant_expr(*ua.evaluated, e.span));
        return p;
      }
    }
    auto n = make_expr();
    n->kind = Expr::Null;
    n->span = e.span;
    n->type = opt_type;
    return n;
  }
  // Variant.is(e: &E): bool
  auto p = make_expr();
  p->kind = Expr::PointerMethod;
  p->span = e.span;
  p->text = "meta_variant_is";
  p->type = Type{"bool"};
  p->symbol = static_cast<int>(scope.variant_index);
  p->cast_type = scope.target_type;
  p->args.push_back(Clone(*e.args[1]));
  return p;
}

}  // namespace Agni
