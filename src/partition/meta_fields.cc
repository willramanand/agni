#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ir/data_layout.h"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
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

E Instantiator::RewriteMetaFieldCall(const Expr& e, const std::string& method,
                                     const MetaScope& scope) {
  const Field& fld = scope.kind == MetaScope::Kind::kVariantField
                         ? scope.enumeration->variants[scope.variant_index]
                               .fields[scope.field_index]
                         : scope.structure->fields[scope.field_index];
  auto make_bool = [&](bool val) {
    auto b = make_expr();
    b->kind = Expr::Boolean;
    b->span = e.span;
    b->text = val ? "true" : "false";
    b->constant = Wide{val ? 1 : 0};
    b->type = Type{"bool"};
    return b;
  };
  auto make_usize = [&](uint64_t val) {
    auto u = make_expr();
    u->kind = Expr::Integer;
    u->literal = Expr::Literal::Number;
    u->span = e.span;
    u->text = std::to_string(val);
    u->constant = Wide{val};
    u->type = Type{"usize"};
    return u;
  };
  auto make_borrow = [&](bool is_mut, const Type& ref_type) {
    auto deref = make_expr();
    deref->kind = Expr::Dereference;
    deref->span = e.span;
    deref->type = scope.target_type;
    deref->is_place = true;
    deref->mutable_place = is_mut;
    deref->args.push_back(Clone(*e.args[1]));
    auto mem = make_expr();
    mem->kind = Expr::Member;
    mem->span = e.span;
    mem->text = fld.name;
    mem->type = scope.field_type;
    mem->field_indices = {scope.field_index};
    mem->is_place = true;
    mem->mutable_place = is_mut;
    mem->args.push_back(std::move(deref));
    auto brw = make_expr();
    brw->kind = Expr::Borrow;
    brw->span = e.span;
    brw->text = is_mut ? "&mut" : "&";
    brw->type = ref_type;
    brw->mutable_place = is_mut;
    brw->args.push_back(std::move(mem));
    return brw;
  };
  if (method == "Field.name") {
    auto s = make_expr();
    s->kind = Expr::Integer;
    s->literal = Expr::Literal::Text;
    s->span = e.span;
    s->text = fld.name;
    s->type = Substitute(e.type);
    return s;
  }
  if (method == "Field.index") {
    return make_usize(scope.field_index);
  }
  if (method == "Field.offset") {
    return make_usize(
        meta_field_offset(program_, scope.target_type, scope.field_index));
  }
  if (method == "Field.has") {
    const Type ann = Substitute(e.instance_call->args[2]);
    const bool found = std::ranges::any_of(
        fld.user_annotations, [&](const UserAnnotation& ua) {
          return ua.resolved_struct == ann.name.str();
        });
    return make_bool(found);
  }
  if (method == "Field.annotation") {
    const Type ann = Substitute(e.instance_call->args[2]);
    const Type opt_type = Substitute(e.type);
    for (const auto& ua : fld.user_annotations) {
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
  if (method == "Field.is") {
    const Type want = Substitute(e.instance_call->args[2]);
    return make_bool(scope.field_type == want);
  }
  if (method == "Field.has_default" || method == "Field.default") {
    const Structure* own = scope.structure ? (scope.structure->instance_of
                                                  ? scope.structure->instance_of
                                                  : scope.structure)
                                           : nullptr;
    const bool has_def = scope.kind == MetaScope::Kind::kStructField &&
                         own != nullptr &&
                         scope.field_index < own->fields.size() &&
                         own->fields[scope.field_index].has_default;
    if (method == "Field.has_default") {
      return make_bool(has_def);
    }
    if (!has_def) {
      Fail(current_unit_, "E0102",
           "`meta::Field.default` called on field '" + fld.name +
               "' which has no default value",
           e.span);
      return make_expr();
    }
    const std::string cname = default_constant_name(own->name, fld.name);
    for (const auto& u : program_.units) {
      if (u->module.name != own->module_name) {
        continue;
      }
      for (const auto& c : u->module.constants) {
        if (c.name == cname && c.expr) {
          auto out = clone_constant_expr(*c.expr, e.span);
          out->type = Substitute(e.type);
          return out;
        }
      }
    }
    Fail(current_unit_, "E0102",
         "`meta::Field.default` could not resolve default value for field '" +
             fld.name + "'",
         e.span);
    return make_expr();
  }
  if (method == "Field.get" || method == "Field.get_mut") {
    const bool is_mut = method == "Field.get_mut";
    return make_borrow(is_mut, Substitute(e.type));
  }
  if (method == "Field.get_in" || method == "Field.get_mut_in") {
    auto pm = make_expr();
    pm->kind = Expr::PointerMethod;
    pm->span = e.span;
    pm->text = method == "Field.get_mut_in" ? "meta_variant_field_mut"
                                            : "meta_variant_field";
    pm->type = Substitute(e.type);
    pm->symbol = static_cast<int>(scope.variant_index);
    pm->field_indices = {scope.field_index};
    pm->cast_type = scope.target_type;
    pm->args.push_back(Clone(*e.args[1]));
    return pm;
  }
  if (method == "Field.get_if_in" || method == "Field.get_mut_if_in") {
    const Type want = Substitute(e.instance_call->args[2]);
    const Type opt_type = Substitute(e.type);
    if (scope.field_type == want) {
      auto pm = make_expr();
      pm->kind = Expr::PointerMethod;
      pm->span = e.span;
      pm->text = method == "Field.get_mut_if_in" ? "meta_variant_field_mut"
                                                 : "meta_variant_field";
      pm->type = opt_type;
      pm->symbol = static_cast<int>(scope.variant_index);
      pm->field_indices = {scope.field_index};
      pm->cast_type = scope.target_type;
      pm->args.push_back(Clone(*e.args[1]));
      return pm;
    }
    auto n = make_expr();
    n->kind = Expr::Null;
    n->span = e.span;
    n->type = opt_type;
    return n;
  }
  const bool is_mut = method == "Field.get_mut_if";
  const Type want = Substitute(e.instance_call->args[2]);
  const Type opt_type = Substitute(e.type);
  if (scope.field_type == want) {
    auto p = make_expr();
    p->kind = Expr::Present;
    p->span = e.span;
    p->type = opt_type;
    p->args.push_back(make_borrow(is_mut, *opt_type.element));
    return p;
  }
  auto n = make_expr();
  n->kind = Expr::Null;
  n->span = e.span;
  n->type = opt_type;
  return n;
}

}  // namespace Agni
