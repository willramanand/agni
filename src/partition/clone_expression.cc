#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir/data_layout.h"
#include "ir/reflection.h"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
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

E Instantiator::Clone(const Expr& e) {
  if (Bailed()) {
    return make_expr();
  }
  const bool keep_place = preserve_place_;
  preserve_place_ = false;
  if (e.kind == Expr::PointerMethod && e.text == "meta_has_hidden") {
    const Type sub_t = Substitute(e.cast_type);
    const bool hidden = meta_has_hidden(
        program_, sub_t, program_.units[current_unit_]->module.name);
    auto b = make_expr();
    b->kind = Expr::Boolean;
    b->span = e.span;
    b->text = hidden ? "true" : "false";
    b->constant = Wide{hidden ? 1 : 0};
    b->type = Type{"bool"};
    return b;
  }
  if (e.kind == Expr::Boolean && e.link_name == deferred_static_assert_mark &&
      e.args.size() == 2 && e.args[0]) {
    CheckDeferredAssert(e);
    auto b = make_expr();
    b->kind = Expr::Boolean;
    b->span = e.span;
    b->text = "true";
    b->constant = Wide{1};
    b->type = Type{"bool"};
    return b;
  }
  if (e.kind == Expr::PointerMethod &&
      (e.text == "meta_fn_annotation" || e.text == "meta_fn_has_annotation")) {
    const Type ann = Substitute(e.cast_type);
    const Structure* found_st =
        ann.form == Type::Named ? FindStructure(ann.name) : nullptr;
    if (!found_st || found_st->meta_annotation_targets == 0) {
      Fail(current_unit_, "E0801",
           "type " + display_diagnostic_type(program_, ann) +
               " is not a `@meta::annotation` struct",
           e.span);
      return make_expr();
    }
    const UserAnnotation* hit = nullptr;
    for (const auto& u : program_.units) {
      for (const auto& fn_item : u->module.functions) {
        if (fn_item.link_name == e.link_name) {
          for (const auto& ua : fn_item.user_annotations) {
            if (ua.resolved_struct == ann.name.str()) {
              hit = &ua;
              break;
            }
          }
          break;
        }
      }
      if (hit) {
        break;
      }
    }
    if (e.text == "meta_fn_has_annotation") {
      const bool found_ann = hit != nullptr;
      auto b = make_expr();
      b->kind = Expr::Boolean;
      b->span = e.span;
      b->text = found_ann ? "true" : "false";
      b->constant = Wide{found_ann ? 1 : 0};
      b->type = Type{"bool"};
      return b;
    }
    const Type opt_type = Type::compose(Type::Optional, ann);
    if (hit && hit->evaluated) {
      auto p = make_expr();
      p->kind = Expr::Present;
      p->span = e.span;
      p->type = opt_type;
      p->args.push_back(clone_constant_expr(*hit->evaluated, e.span));
      return p;
    }
    auto n = make_expr();
    n->kind = Expr::Null;
    n->span = e.span;
    n->type = opt_type;
    return n;
  }
  if (e.kind == Expr::PointerMethod &&
      (e.text == "reflect_type_annotation" ||
       e.text == "reflect_field_annotation" ||
       e.text == "reflect_variant_annotation")) {
    const Type target = Substitute(e.cast_type);
    const Type opt_type = Substitute(e.type);
    const Type& ann = *opt_type.element;
    const Structure* found_st =
        ann.form == Type::Named ? FindStructure(ann.name) : nullptr;
    if (!found_st || found_st->meta_annotation_targets == 0) {
      Fail(current_unit_, "E0801",
           "type " + display_diagnostic_type(program_, ann) +
               " is not a `@meta::annotation` struct",
           e.span);
      return make_expr();
    }
    if (e.text == "reflect_field_annotation") {
      std::string why;
      if (!ReflectDescriptor(program_, target, why)) {
        Fail(current_unit_, "E0102", why, e.span);
        return make_expr();
      }
    } else if (e.text == "reflect_variant_annotation" &&
               !is_meta_enum(program_, target)) {
      Fail(current_unit_, "E0102",
           "type " + display_diagnostic_type(program_, target) +
               " is not an enum (expected an `enum`)",
           e.span);
      return make_expr();
    }
  }
  if (e.kind == Expr::Call && e.instance_call && e.instance_call->generic &&
      e.instance_call->generic->builtin) {
    if (program_.builtin_family(*e.instance_call->generic) ==
        BuiltinFamily::Meta) {
      if (e.instance_call->generic->name.starts_with("Field.")) {
        const MetaScope* scope =
            e.args.empty() ? nullptr : FindMetaScope(e.args[0]->symbol);
        if (!scope || scope->kind == MetaScope::Kind::kVariant) {
          Fail(current_unit_, "E0805",
               "`meta::Field` method has no enclosing `const for` iteration",
               e.span);
          return make_expr();
        }
        const MetaScope scope_copy = *scope;
        return RewriteMetaFieldCall(e, e.instance_call->generic->name,
                                    scope_copy);
      }
      if (e.instance_call->generic->name.starts_with("Variant.")) {
        const MetaScope* scope =
            e.args.empty() ? nullptr : FindMetaScope(e.args[0]->symbol);
        if (!scope || scope->kind != MetaScope::Kind::kVariant) {
          Fail(current_unit_, "E0805",
               "`meta::Variant` method has no enclosing `const for` iteration",
               e.span);
          return make_expr();
        }
        const MetaScope scope_copy = *scope;
        return RewriteMetaVariantCall(e, e.instance_call->generic->name,
                                      scope_copy);
      }
      if (e.instance_call->generic->name.starts_with("Method.")) {
        const MetaScope* scope =
            e.args.empty() ? nullptr : FindMetaScope(e.args[0]->symbol);
        if (!scope || scope->kind != MetaScope::Kind::kMethod ||
            !scope->method) {
          Fail(current_unit_, "E0805",
               "`meta::Method` method has no enclosing `const for` iteration",
               e.span);
          return make_expr();
        }
        const MetaScope scope_copy = *scope;
        return RewriteMetaMethodCall(e, e.instance_call->generic->name,
                                     scope_copy);
      }
      if (e.instance_call->generic->name.starts_with("Type.") &&
          !e.args.empty()) {
        const std::string& method = e.instance_call->generic->name;
        const Type recv_type = Substitute(e.args[0]->type);
        Type target = recv_type;
        if (recv_type.form == Type::Named) {
          if (const Structure* st = FindStructure(recv_type.name);
              st && !st->instance_args.empty()) {
            target = st->instance_args[0];
          }
        }
        if (method == "Type.name") {
          auto s = make_expr();
          s->kind = Expr::Integer;
          s->literal = Expr::Literal::Text;
          s->span = e.span;
          if (target.form == Type::Named) {
            if (const Structure* st = FindStructure(target.name)) {
              s->text = st->name;
            } else if (const Enumeration* en = FindEnumeration(target.name)) {
              s->text = en->name;
            }
          }
          if (s->text.empty()) {
            s->text = display_type(target);
          }
          s->type = Substitute(e.type);
          return s;
        }
        const Type ann = Substitute(e.instance_call->args[1]);
        const Structure* found_st =
            ann.form == Type::Named ? FindStructure(ann.name) : nullptr;
        if (!found_st || found_st->meta_annotation_targets == 0) {
          Fail(current_unit_, "E0801",
               "type " + display_diagnostic_type(program_, ann) +
                   " is not a `@meta::annotation` struct",
               e.span);
          return make_expr();
        }
        const std::vector<UserAnnotation>* list = nullptr;
        if (target.form == Type::Named) {
          if (const Structure* st = FindStructure(target.name)) {
            list = &st->user_annotations;
          } else if (const Enumeration* en = FindEnumeration(target.name)) {
            list = &en->user_annotations;
          }
        }
        const UserAnnotation* hit = nullptr;
        if (list) {
          for (const auto& ua : *list) {
            if (ua.resolved_struct == ann.name.str()) {
              hit = &ua;
              break;
            }
          }
        }
        if (method == "Type.has") {
          const bool found_ann = hit != nullptr;
          auto b = make_expr();
          b->kind = Expr::Boolean;
          b->span = e.span;
          b->text = found_ann ? "true" : "false";
          b->constant = Wide{found_ann ? 1 : 0};
          b->type = Type{"bool"};
          return b;
        }
        const Type opt_type = Substitute(e.type);
        if (hit && hit->evaluated) {
          auto p = make_expr();
          p->kind = Expr::Present;
          p->span = e.span;
          p->type = opt_type;
          p->args.push_back(clone_constant_expr(*hit->evaluated, e.span));
          return p;
        }
        auto n = make_expr();
        n->kind = Expr::Null;
        n->span = e.span;
        n->type = opt_type;
        return n;
      }
    }
  }
  if (e.kind == Expr::Member && !keep_place && e.args.size() == 1 &&
      e.args[0]->kind == Expr::Name) {
    const int bound_sym = RemapSymbol(e.args[0]->symbol);
    if (const auto found = const_struct_bindings_.find(bound_sym);
        found != const_struct_bindings_.end()) {
      const Expr* init = found->second;
      std::optional<size_t> idx;
      if (!e.field_indices.empty() && e.field_indices[0] < init->args.size()) {
        idx = e.field_indices[0];
      } else {
        for (size_t i = 0;
             i < init->field_names.size() && i < init->args.size(); ++i) {
          if (init->field_names[i] == e.text) {
            idx = i;
            break;
          }
        }
      }
      if (idx) {
        return clone_constant_expr(*init->args[*idx], e.span);
      }
    }
  }
  static const std::map<std::string, std::string, std::less<>> kOrderingTests =
      {{"is_lt", "<"}, {"is_le", "<="}, {"is_gt", ">"}, {"is_ge", ">="}};
  const auto test = (e.kind == Expr::Call || e.kind == Expr::MethodCall) &&
                            e.args.size() == 1 && StdOpsCall(*e.args[0]) &&
                            e.args[0]->text == "compare"
                        ? kOrderingTests.find(e.text)
                        : kOrderingTests.end();
  if (test != kOrderingTests.end()) {
    ordering_compare_ = e.args[0].get();
    auto inner = Clone(*e.args[0]);
    ordering_compare_ = nullptr;
    if (inner->link_name.StartsWith(
            "crux_bound$")) {  // a scalar T: kept for here
      return BuiltinOperator(inner, test->second, true);
    }
    // A user type: the ordering test call on its compare result, as written.
    auto c = CloneNode(e);
    c->args.push_back(std::move(inner));
    return FinishClone(e, std::move(c));
  }
  const bool wrapped_compare = &e == ordering_compare_;
  auto c = CloneNode(e);
  for (size_t i = 0; i < e.args.size(); ++i) {
    if (i == 0 &&
        (e.kind == Expr::Borrow ||
         (keep_place && (e.kind == Expr::Member || e.kind == Expr::Index)))) {
      preserve_place_ = true;
    }
    c->args.push_back(Clone(*e.args[i]));
    preserve_place_ = false;
    if (Bailed()) {
      return make_expr();
    }
  }
  if (StdOpsCall(e) && !StatementConformance(e, *c)) {
    const bool is_eq = program_.is_lang_item(LangItem::Eq, e.bound_interface) &&
                       e.text == "eq";
    const bool backed_eq = [&] {
      if (!is_eq || c->args.empty() || !program_.enumerations) {
        return false;
      }
      Type t = c->args[0]->type;
      while (t.reference()) {
        t = *t.element;
      }
      if (t.form != Type::Named) {
        return false;
      }
      const Enumeration* en = FindEnumeration(t.name);
      return en != nullptr && en->has_backing_int();
    }();
    if (ScalarReceiver(*c) || backed_eq) {
      static const std::map<std::string, std::string, std::less<>> kOperators =
          {{"add", "+"},   {"sub", "-"},    {"mul", "*"},   {"div", "/"},
           {"rem", "%"},   {"bitand", "&"}, {"bitor", "|"}, {"bitxor", "^"},
           {"shl", "<<"},  {"shr", ">>"},   {"eq", "=="},   {"neg", "-"},
           {"bitnot", "~"}};
      if (const auto op = kOperators.find(e.text); op != kOperators.end()) {
        return BuiltinOperator(c, op->second, e.text == "eq");
      }
      if (ScalarReceiver(*c)) {
        if (e.text == "compare" && wrapped_compare) {
          c->link_name = e.link_name;  // the enclosing ordering test lowers it
          return c;
        }
        if (e.text == "compare") {
          Type self = c->args[0]->type;
          while (self.reference()) {
            self = *self.element;
          }
          const std::string target_name = self.name.str() + ".compare";
          for (const auto& u : program_.units) {
            if (std::ranges::none_of(u->module.interfaces,
                                     [&](const Interface& i) {
                                       return &i == e.bound_interface;
                                     })) {
              continue;
            }
            for (const auto& fn : u->module.functions) {
              if (fn.name == target_name) {
                c->kind = Expr::Call;
                c->link_name = fn.link_name;
                c->bound_interface = nullptr;
                c->bound_arguments.reset();
                return FinishClone(e, std::move(c));
              }
            }
          }
        }
        Fail(current_unit_, "E0901",
             "'" + e.text + "' on builtin " +
                 display_diagnostic_type(program_, c->args[0]->type) +
                 " in a generic instance is not implemented; use the operator",
             e.span);
        return make_expr();
      }
    }
  }
  return FinishClone(e, std::move(c));
}

}  // namespace Agni
