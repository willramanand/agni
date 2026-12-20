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
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni {

E Instantiator::Clone(const Expr& e) {
  if (Bailed()) {
    return MakeExpr();
  }
  const bool keep_place = preserve_place_;
  preserve_place_ = false;
  if (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "meta_has_hidden") {
    const Type sub_t = Substitute(e.m_CastType);
    const bool hidden = meta_has_hidden(
        program_, sub_t, program_.m_Units[current_unit_]->m_Module.m_Name);
    auto b = MakeExpr();
    b->m_Kind = Expr::Kind::Boolean;
    b->m_Span = e.m_Span;
    b->m_Text = hidden ? "true" : "false";
    b->m_Constant = Wide{hidden ? 1 : 0};
    b->m_Type = Type{"bool"};
    return b;
  }
  if (e.m_Kind == Expr::Kind::Boolean && e.m_LinkName == deferred_static_assert_mark &&
      e.m_Args.size() == 2 && e.m_Args[0]) {
    CheckDeferredAssert(e);
    auto b = MakeExpr();
    b->m_Kind = Expr::Kind::Boolean;
    b->m_Span = e.m_Span;
    b->m_Text = "true";
    b->m_Constant = Wide{1};
    b->m_Type = Type{"bool"};
    return b;
  }
  if (e.m_Kind == Expr::Kind::PointerMethod &&
      (e.m_Text == "meta_fn_annotation" || e.m_Text == "meta_fn_has_annotation")) {
    const Type ann = Substitute(e.m_CastType);
    const Structure* found_st =
        ann.m_Form == Type::Form::Named ? FindStructure(ann.m_Name) : nullptr;
    if (!found_st || found_st->m_MetaAnnotationTargets == 0) {
      Fail(current_unit_, "E0801",
           "type " + DisplayDiagnosticType(program_, ann) +
               " is not a `@meta::annotation` struct",
           e.m_Span);
      return MakeExpr();
    }
    const UserAnnotation* hit = nullptr;
    for (const auto& u : program_.m_Units) {
      for (const auto& fn_item : u->m_Module.m_Functions) {
        if (fn_item.m_LinkName == e.m_LinkName) {
          for (const auto& ua : fn_item.m_UserAnnotations) {
            if (ua.m_ResolvedStruct == ann.m_Name.Str()) {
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
    if (e.m_Text == "meta_fn_has_annotation") {
      const bool found_ann = hit != nullptr;
      auto b = MakeExpr();
      b->m_Kind = Expr::Kind::Boolean;
      b->m_Span = e.m_Span;
      b->m_Text = found_ann ? "true" : "false";
      b->m_Constant = Wide{found_ann ? 1 : 0};
      b->m_Type = Type{"bool"};
      return b;
    }
    const Type opt_type = Type::Compose(Type::Form::Optional, ann);
    if (hit && hit->m_Evaluated) {
      auto p = MakeExpr();
      p->m_Kind = Expr::Kind::Present;
      p->m_Span = e.m_Span;
      p->m_Type = opt_type;
      p->m_Args.push_back(clone_constant_expr(*hit->m_Evaluated, e.m_Span));
      return p;
    }
    auto n = MakeExpr();
    n->m_Kind = Expr::Kind::Null;
    n->m_Span = e.m_Span;
    n->m_Type = opt_type;
    return n;
  }
  if (e.m_Kind == Expr::Kind::PointerMethod &&
      (e.m_Text == "reflect_type_annotation" ||
       e.m_Text == "reflect_field_annotation" ||
       e.m_Text == "reflect_variant_annotation")) {
    const Type target = Substitute(e.m_CastType);
    const Type opt_type = Substitute(e.m_Type);
    const Type& ann = *opt_type.m_Element;
    const Structure* found_st =
        ann.m_Form == Type::Form::Named ? FindStructure(ann.m_Name) : nullptr;
    if (!found_st || found_st->m_MetaAnnotationTargets == 0) {
      Fail(current_unit_, "E0801",
           "type " + DisplayDiagnosticType(program_, ann) +
               " is not a `@meta::annotation` struct",
           e.m_Span);
      return MakeExpr();
    }
    if (e.m_Text == "reflect_field_annotation") {
      std::string why;
      if (!ReflectDescriptor(program_, target, why)) {
        Fail(current_unit_, "E0102", why, e.m_Span);
        return MakeExpr();
      }
    } else if (e.m_Text == "reflect_variant_annotation" &&
               !is_meta_enum(program_, target)) {
      Fail(current_unit_, "E0102",
           "type " + DisplayDiagnosticType(program_, target) +
               " is not an enum (expected an `enum`)",
           e.m_Span);
      return MakeExpr();
    }
  }
  if (e.m_Kind == Expr::Kind::Call && e.m_InstanceCall && e.m_InstanceCall->m_Generic &&
      e.m_InstanceCall->m_Generic->m_Builtin) {
    if (program_.BuiltinFamily(*e.m_InstanceCall->m_Generic) ==
        BuiltinFamily::Meta) {
      if (e.m_InstanceCall->m_Generic->m_Name.starts_with("Field.")) {
        const MetaScope* scope =
            e.m_Args.empty() ? nullptr : FindMetaScope(e.m_Args[0]->m_Symbol);
        if (!scope || scope->kind == MetaScope::Kind::kVariant) {
          Fail(current_unit_, "E0805",
               "`meta::Field` method has no enclosing `const for` iteration",
               e.m_Span);
          return MakeExpr();
        }
        const MetaScope scope_copy = *scope;
        return RewriteMetaFieldCall(e, e.m_InstanceCall->m_Generic->m_Name,
                                    scope_copy);
      }
      if (e.m_InstanceCall->m_Generic->m_Name.starts_with("Variant.")) {
        const MetaScope* scope =
            e.m_Args.empty() ? nullptr : FindMetaScope(e.m_Args[0]->m_Symbol);
        if (!scope || scope->kind != MetaScope::Kind::kVariant) {
          Fail(current_unit_, "E0805",
               "`meta::Variant` method has no enclosing `const for` iteration",
               e.m_Span);
          return MakeExpr();
        }
        const MetaScope scope_copy = *scope;
        return RewriteMetaVariantCall(e, e.m_InstanceCall->m_Generic->m_Name,
                                      scope_copy);
      }
      if (e.m_InstanceCall->m_Generic->m_Name.starts_with("Method.")) {
        const MetaScope* scope =
            e.m_Args.empty() ? nullptr : FindMetaScope(e.m_Args[0]->m_Symbol);
        if (!scope || scope->kind != MetaScope::Kind::kMethod ||
            !scope->method) {
          Fail(current_unit_, "E0805",
               "`meta::Method` method has no enclosing `const for` iteration",
               e.m_Span);
          return MakeExpr();
        }
        const MetaScope scope_copy = *scope;
        return RewriteMetaMethodCall(e, e.m_InstanceCall->m_Generic->m_Name,
                                     scope_copy);
      }
      if (e.m_InstanceCall->m_Generic->m_Name.starts_with("Type.") &&
          !e.m_Args.empty()) {
        const std::string& method = e.m_InstanceCall->m_Generic->m_Name;
        const Type recv_type = Substitute(e.m_Args[0]->m_Type);
        Type target = recv_type;
        if (recv_type.m_Form == Type::Form::Named) {
          if (const Structure* st = FindStructure(recv_type.m_Name);
              st && !st->m_InstanceArgs.empty()) {
            target = st->m_InstanceArgs[0];
          }
        }
        if (method == "Type.name") {
          auto s = MakeExpr();
          s->m_Kind = Expr::Kind::Integer;
          s->m_Literal = Expr::Literal::Text;
          s->m_Span = e.m_Span;
          if (target.m_Form == Type::Form::Named) {
            if (const Structure* st = FindStructure(target.m_Name)) {
              s->m_Text = st->m_Name;
            } else if (const Enumeration* en = FindEnumeration(target.m_Name)) {
              s->m_Text = en->m_Name;
            }
          }
          if (s->m_Text.empty()) {
            s->m_Text = DisplayType(target);
          }
          s->m_Type = Substitute(e.m_Type);
          return s;
        }
        const Type ann = Substitute(e.m_InstanceCall->m_Args[1]);
        const Structure* found_st =
            ann.m_Form == Type::Form::Named ? FindStructure(ann.m_Name) : nullptr;
        if (!found_st || found_st->m_MetaAnnotationTargets == 0) {
          Fail(current_unit_, "E0801",
               "type " + DisplayDiagnosticType(program_, ann) +
                   " is not a `@meta::annotation` struct",
               e.m_Span);
          return MakeExpr();
        }
        const std::vector<UserAnnotation>* list = nullptr;
        if (target.m_Form == Type::Form::Named) {
          if (const Structure* st = FindStructure(target.m_Name)) {
            list = &st->m_UserAnnotations;
          } else if (const Enumeration* en = FindEnumeration(target.m_Name)) {
            list = &en->m_UserAnnotations;
          }
        }
        const UserAnnotation* hit = nullptr;
        if (list) {
          for (const auto& ua : *list) {
            if (ua.m_ResolvedStruct == ann.m_Name.Str()) {
              hit = &ua;
              break;
            }
          }
        }
        if (method == "Type.has") {
          const bool found_ann = hit != nullptr;
          auto b = MakeExpr();
          b->m_Kind = Expr::Kind::Boolean;
          b->m_Span = e.m_Span;
          b->m_Text = found_ann ? "true" : "false";
          b->m_Constant = Wide{found_ann ? 1 : 0};
          b->m_Type = Type{"bool"};
          return b;
        }
        const Type opt_type = Substitute(e.m_Type);
        if (hit && hit->m_Evaluated) {
          auto p = MakeExpr();
          p->m_Kind = Expr::Kind::Present;
          p->m_Span = e.m_Span;
          p->m_Type = opt_type;
          p->m_Args.push_back(clone_constant_expr(*hit->m_Evaluated, e.m_Span));
          return p;
        }
        auto n = MakeExpr();
        n->m_Kind = Expr::Kind::Null;
        n->m_Span = e.m_Span;
        n->m_Type = opt_type;
        return n;
      }
    }
  }
  if (e.m_Kind == Expr::Kind::Member && !keep_place && e.m_Args.size() == 1 &&
      e.m_Args[0]->m_Kind == Expr::Kind::Name) {
    const int bound_sym = RemapSymbol(e.m_Args[0]->m_Symbol);
    if (const auto found = const_struct_bindings_.find(bound_sym);
        found != const_struct_bindings_.end()) {
      const Expr* init = found->second;
      std::optional<size_t> idx;
      if (!e.m_FieldIndices.empty() && e.m_FieldIndices[0] < init->m_Args.size()) {
        idx = e.m_FieldIndices[0];
      } else {
        for (size_t i = 0;
             i < init->m_FieldNames.size() && i < init->m_Args.size(); ++i) {
          if (init->m_FieldNames[i] == e.m_Text) {
            idx = i;
            break;
          }
        }
      }
      if (idx) {
        return clone_constant_expr(*init->m_Args[*idx], e.m_Span);
      }
    }
  }
  static const std::map<std::string, std::string, std::less<>> kOrderingTests =
      {{"is_lt", "<"}, {"is_le", "<="}, {"is_gt", ">"}, {"is_ge", ">="}};
  const auto test = (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall) &&
                            e.m_Args.size() == 1 && StdOpsCall(*e.m_Args[0]) &&
                            e.m_Args[0]->m_Text == "compare"
                        ? kOrderingTests.find(e.m_Text)
                        : kOrderingTests.end();
  if (test != kOrderingTests.end()) {
    ordering_compare_ = e.m_Args[0].Get();
    auto inner = Clone(*e.m_Args[0]);
    ordering_compare_ = nullptr;
    if (inner->m_LinkName.StartsWith(
            "crux_bound$")) {  // a scalar T: kept for here
      return BuiltinOperator(inner, test->second, true);
    }
    // A user type: the ordering test call on its compare result, as written.
    auto c = CloneNode(e);
    c->m_Args.push_back(std::move(inner));
    return FinishClone(e, std::move(c));
  }
  const bool wrapped_compare = &e == ordering_compare_;
  auto c = CloneNode(e);
  for (size_t i = 0; i < e.m_Args.size(); ++i) {
    if (i == 0 &&
        (e.m_Kind == Expr::Kind::Borrow ||
         (keep_place && (e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Index)))) {
      preserve_place_ = true;
    }
    c->m_Args.push_back(Clone(*e.m_Args[i]));
    preserve_place_ = false;
    if (Bailed()) {
      return MakeExpr();
    }
  }
  if (StdOpsCall(e) && !StatementConformance(e, *c)) {
    const bool is_eq = program_.IsLangItem(LangItem::Eq, e.m_BoundInterface) &&
                       e.m_Text == "eq";
    const bool backed_eq = [&] {
      if (!is_eq || c->m_Args.empty() || !program_.m_Enumerations) {
        return false;
      }
      Type t = c->m_Args[0]->m_Type;
      while (t.Reference()) {
        t = *t.m_Element;
      }
      if (t.m_Form != Type::Form::Named) {
        return false;
      }
      const Enumeration* en = FindEnumeration(t.m_Name);
      return en != nullptr && en->HasBackingInt();
    }();
    if (ScalarReceiver(*c) || backed_eq) {
      static const std::map<std::string, std::string, std::less<>> kOperators =
          {{"add", "+"},   {"sub", "-"},    {"mul", "*"},   {"div", "/"},
           {"rem", "%"},   {"bitand", "&"}, {"bitor", "|"}, {"bitxor", "^"},
           {"shl", "<<"},  {"shr", ">>"},   {"eq", "=="},   {"neg", "-"},
           {"bitnot", "~"}};
      if (const auto op = kOperators.find(e.m_Text); op != kOperators.end()) {
        return BuiltinOperator(c, op->second, e.m_Text == "eq");
      }
      if (ScalarReceiver(*c)) {
        if (e.m_Text == "compare" && wrapped_compare) {
          c->m_LinkName = e.m_LinkName;  // the enclosing ordering test lowers it
          return c;
        }
        if (e.m_Text == "compare") {
          Type self = c->m_Args[0]->m_Type;
          while (self.Reference()) {
            self = *self.m_Element;
          }
          const std::string target_name = self.m_Name.Str() + ".compare";
          for (const auto& u : program_.m_Units) {
            if (std::ranges::none_of(u->m_Module.m_Interfaces,
                                     [&](const Interface& i) {
                                       return &i == e.m_BoundInterface;
                                     })) {
              continue;
            }
            for (const auto& fn : u->m_Module.m_Functions) {
              if (fn.m_Name == target_name) {
                c->m_Kind = Expr::Kind::Call;
                c->m_LinkName = fn.m_LinkName;
                c->m_BoundInterface = nullptr;
                c->m_BoundArguments.reset();
                return FinishClone(e, std::move(c));
              }
            }
          }
        }
        Fail(current_unit_, "E0901",
             "'" + e.m_Text + "' on builtin " +
                 DisplayDiagnosticType(program_, c->m_Args[0]->m_Type) +
                 " in a generic instance is not implemented; use the operator",
             e.m_Span);
        return MakeExpr();
      }
    }
  }
  return FinishClone(e, std::move(c));
}

}  // namespace Agni
