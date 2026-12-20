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
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni {

E Instantiator::RewriteMetaFieldCall(const Expr& e, const std::string& method,
                                     const MetaScope& scope) {
  const Field& fld = scope.kind == MetaScope::Kind::kVariantField
                         ? scope.enumeration->m_Variants[scope.variant_index]
                               .m_Fields[scope.field_index]
                         : scope.structure->m_Fields[scope.field_index];
  auto make_bool = [&](bool val) {
    auto b = MakeExpr();
    b->m_Kind = Expr::Kind::Boolean;
    b->m_Span = e.m_Span;
    b->m_Text = val ? "true" : "false";
    b->m_Constant = Wide{val ? 1 : 0};
    b->m_Type = Type{"bool"};
    return b;
  };
  auto make_usize = [&](uint64_t val) {
    auto u = MakeExpr();
    u->m_Kind = Expr::Kind::Integer;
    u->m_Literal = Expr::Literal::Number;
    u->m_Span = e.m_Span;
    u->m_Text = std::to_string(val);
    u->m_Constant = Wide{val};
    u->m_Type = Type{"usize"};
    return u;
  };
  auto make_borrow = [&](bool is_mut, const Type& ref_type) {
    auto deref = MakeExpr();
    deref->m_Kind = Expr::Kind::Dereference;
    deref->m_Span = e.m_Span;
    deref->m_Type = scope.target_type;
    deref->m_IsPlace = true;
    deref->m_MutablePlace = is_mut;
    deref->m_Args.push_back(Clone(*e.m_Args[1]));
    auto mem = MakeExpr();
    mem->m_Kind = Expr::Kind::Member;
    mem->m_Span = e.m_Span;
    mem->m_Text = fld.m_Name;
    mem->m_Type = scope.field_type;
    mem->m_FieldIndices = {scope.field_index};
    mem->m_IsPlace = true;
    mem->m_MutablePlace = is_mut;
    mem->m_Args.push_back(std::move(deref));
    auto brw = MakeExpr();
    brw->m_Kind = Expr::Kind::Borrow;
    brw->m_Span = e.m_Span;
    brw->m_Text = is_mut ? "&mut" : "&";
    brw->m_Type = ref_type;
    brw->m_MutablePlace = is_mut;
    brw->m_Args.push_back(std::move(mem));
    return brw;
  };
  if (method == "Field.name") {
    auto s = MakeExpr();
    s->m_Kind = Expr::Kind::Integer;
    s->m_Literal = Expr::Literal::Text;
    s->m_Span = e.m_Span;
    s->m_Text = fld.m_Name;
    s->m_Type = Substitute(e.m_Type);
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
    const Type ann = Substitute(e.m_InstanceCall->m_Args[2]);
    const bool found = std::ranges::any_of(
        fld.m_UserAnnotations, [&](const UserAnnotation& ua) {
          return ua.m_ResolvedStruct == ann.m_Name.Str();
        });
    return make_bool(found);
  }
  if (method == "Field.annotation") {
    const Type ann = Substitute(e.m_InstanceCall->m_Args[2]);
    const Type opt_type = Substitute(e.m_Type);
    for (const auto& ua : fld.m_UserAnnotations) {
      if (ua.m_ResolvedStruct == ann.m_Name.Str() && ua.m_Evaluated) {
        auto p = MakeExpr();
        p->m_Kind = Expr::Kind::Present;
        p->m_Span = e.m_Span;
        p->m_Type = opt_type;
        p->m_Args.push_back(clone_constant_expr(*ua.m_Evaluated, e.m_Span));
        return p;
      }
    }
    auto n = MakeExpr();
    n->m_Kind = Expr::Kind::Null;
    n->m_Span = e.m_Span;
    n->m_Type = opt_type;
    return n;
  }
  if (method == "Field.is") {
    const Type want = Substitute(e.m_InstanceCall->m_Args[2]);
    return make_bool(scope.field_type == want);
  }
  if (method == "Field.has_default" || method == "Field.default") {
    const Structure* own = scope.structure ? (scope.structure->m_InstanceOf
                                                  ? scope.structure->m_InstanceOf
                                                  : scope.structure)
                                           : nullptr;
    const bool has_def = scope.kind == MetaScope::Kind::kStructField &&
                         own != nullptr &&
                         scope.field_index < own->m_Fields.size() &&
                         own->m_Fields[scope.field_index].m_HasDefault;
    if (method == "Field.has_default") {
      return make_bool(has_def);
    }
    if (!has_def) {
      Fail(current_unit_, "E0102",
           "`meta::Field.default` called on field '" + fld.m_Name +
               "' which has no default value",
           e.m_Span);
      return MakeExpr();
    }
    const std::string cname = DefaultConstantName(own->m_Name, fld.m_Name);
    for (const auto& u : program_.m_Units) {
      if (u->m_Module.m_Name != own->m_ModuleName) {
        continue;
      }
      for (const auto& c : u->m_Module.m_Constants) {
        if (c.m_Name == cname && c.m_Expr) {
          auto out = clone_constant_expr(*c.m_Expr, e.m_Span);
          out->m_Type = Substitute(e.m_Type);
          return out;
        }
      }
    }
    Fail(current_unit_, "E0102",
         "`meta::Field.default` could not resolve default value for field '" +
             fld.m_Name + "'",
         e.m_Span);
    return MakeExpr();
  }
  if (method == "Field.get" || method == "Field.get_mut") {
    const bool is_mut = method == "Field.get_mut";
    return make_borrow(is_mut, Substitute(e.m_Type));
  }
  if (method == "Field.get_in" || method == "Field.get_mut_in") {
    auto pm = MakeExpr();
    pm->m_Kind = Expr::Kind::PointerMethod;
    pm->m_Span = e.m_Span;
    pm->m_Text = method == "Field.get_mut_in" ? "meta_variant_field_mut"
                                            : "meta_variant_field";
    pm->m_Type = Substitute(e.m_Type);
    pm->m_Symbol = static_cast<int>(scope.variant_index);
    pm->m_FieldIndices = {scope.field_index};
    pm->m_CastType = scope.target_type;
    pm->m_Args.push_back(Clone(*e.m_Args[1]));
    return pm;
  }
  if (method == "Field.get_if_in" || method == "Field.get_mut_if_in") {
    const Type want = Substitute(e.m_InstanceCall->m_Args[2]);
    const Type opt_type = Substitute(e.m_Type);
    if (scope.field_type == want) {
      auto pm = MakeExpr();
      pm->m_Kind = Expr::Kind::PointerMethod;
      pm->m_Span = e.m_Span;
      pm->m_Text = method == "Field.get_mut_if_in" ? "meta_variant_field_mut"
                                                 : "meta_variant_field";
      pm->m_Type = opt_type;
      pm->m_Symbol = static_cast<int>(scope.variant_index);
      pm->m_FieldIndices = {scope.field_index};
      pm->m_CastType = scope.target_type;
      pm->m_Args.push_back(Clone(*e.m_Args[1]));
      return pm;
    }
    auto n = MakeExpr();
    n->m_Kind = Expr::Kind::Null;
    n->m_Span = e.m_Span;
    n->m_Type = opt_type;
    return n;
  }
  const bool is_mut = method == "Field.get_mut_if";
  const Type want = Substitute(e.m_InstanceCall->m_Args[2]);
  const Type opt_type = Substitute(e.m_Type);
  if (scope.field_type == want) {
    auto p = MakeExpr();
    p->m_Kind = Expr::Kind::Present;
    p->m_Span = e.m_Span;
    p->m_Type = opt_type;
    p->m_Args.push_back(make_borrow(is_mut, *opt_type.m_Element));
    return p;
  }
  auto n = MakeExpr();
  n->m_Kind = Expr::Kind::Null;
  n->m_Span = e.m_Span;
  n->m_Type = opt_type;
  return n;
}

}  // namespace Agni
