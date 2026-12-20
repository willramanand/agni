#include <cstddef>
#include <map>
#include <memory>
#include <optional>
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

namespace {
static std::optional<bool> EvalMetaConstBool(const Expr& e) {
  if (e.m_Kind == Expr::Kind::Boolean && e.m_Constant) {
    return *e.m_Constant != 0;
  }
  if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "!" && e.m_Args.size() == 1 &&
      e.m_Args[0]) {
    if (const auto inner = EvalMetaConstBool(*e.m_Args[0])) {
      return !*inner;
    }
    return std::nullopt;
  }
  if (e.m_Kind == Expr::Kind::Binary && e.m_Args.size() == 2 && e.m_Args[0] && e.m_Args[1]) {
    if (e.m_Text == "&&") {
      const auto l = EvalMetaConstBool(*e.m_Args[0]);
      if (l && !*l) {
        return false;
      }
      const auto r = EvalMetaConstBool(*e.m_Args[1]);
      if (l && r) {
        return *l && *r;
      }
      return std::nullopt;
    }
    if (e.m_Text == "||") {
      const auto l = EvalMetaConstBool(*e.m_Args[0]);
      if (l && *l) {
        return true;
      }
      const auto r = EvalMetaConstBool(*e.m_Args[1]);
      if (l && r) {
        return *l || *r;
      }
      return std::nullopt;
    }
    const auto is_int_or_bool = [](const Expr& x) {
      return (x.m_Kind == Expr::Kind::Integer || x.m_Kind == Expr::Kind::Boolean) && x.m_Constant;
    };
    if (is_int_or_bool(*e.m_Args[0]) && is_int_or_bool(*e.m_Args[1])) {
      const Wide& l = *e.m_Args[0]->m_Constant;
      const Wide& r = *e.m_Args[1]->m_Constant;
      if (e.m_Text == "==") {
        return l == r;
      }
      if (e.m_Text == "!=") {
        return l != r;
      }
      if (e.m_Text == "<") {
        return l < r;
      }
      if (e.m_Text == "<=") {
        return l <= r;
      }
      if (e.m_Text == ">") {
        return l > r;
      }
      if (e.m_Text == ">=") {
        return l >= r;
      }
    }
  }
  return std::nullopt;
}
}  // namespace
S Instantiator::Clone(const Stmt& s) {
  if (Bailed()) {
    return MakeStmt();
  }
  if (s.m_Kind == Stmt::Kind::ConstFor && s.m_ConstFor && s.m_Body) {
    const std::string& site_module = program_.m_Units[current_unit_]->m_Module.m_Name;
    auto out = MakeStmt();
    out->m_Kind = Stmt::Kind::ConstFor;
    out->m_Span = s.m_Span;
    out->m_Name = s.m_Name;
    out->m_Label = s.m_Label;
    out->m_Type = Type{"void"};
    out->m_Symbol = s.m_Symbol;
    if (s.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::Variants) {
      const Type target = Substitute(s.m_ConstFor->m_TargetType);
      if (!is_meta_enum(program_, target)) {
        Fail(request_unit_, "E0102",
             "type " + DisplayDiagnosticType(program_, target) +
                 " does not implement meta::Enum (expected an `enum`)",
             s.m_Span);
        return out;
      }
      const Enumeration* en = FindEnumeration(target.m_Name);
      if (!en) {
        Fail(request_unit_, "E0102",
             "type " + DisplayDiagnosticType(program_, target) +
                 " is not a concrete enum",
             s.m_Span);
        return out;
      }
      for (size_t i = 0; i < en->m_Variants.size(); ++i) {
        if (en->m_Variants[i].m_Inactive) {
          continue;
        }
        MetaScope scope;
        scope.kind = MetaScope::Kind::kVariant;
        scope.var_symbol = s.m_Symbol;
        scope.target_type = target;
        scope.enumeration = en;
        scope.variant_index = i;
        scope.site_module = site_module;
        meta_scopes_.push_back(std::move(scope));
        symbol_remaps_.emplace_back();
        out->m_Statements.push_back(Clone(*s.m_Body));
        symbol_remaps_.pop_back();
        meta_scopes_.pop_back();
      }
      return out;
    }
    if (s.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::VariantFields) {
      const MetaScope* parent =
          FindMetaScope(s.m_ConstFor->m_ParentVariantSymbol);
      if (!parent || parent->kind != MetaScope::Kind::kVariant ||
          !parent->enumeration) {
        Fail(request_unit_, "E0805",
             "`v.fields()` has no enclosing `meta::variants<E>()` iteration",
             s.m_Span);
        return out;
      }
      const Enumeration* parent_enum = parent->enumeration;
      const size_t parent_variant_index = parent->variant_index;
      const Type parent_target = parent->target_type;
      const Variant& var = parent_enum->m_Variants[parent_variant_index];
      for (size_t i = 0; i < var.m_Fields.size(); ++i) {
        const Field& field = var.m_Fields[i];
        if (!s.m_ConstFor->m_Bounds.empty()) {
          if (!writable_program_) {
            RequestSerialBail();
            return out;
          }
          if (const auto why = const_for_bound_miss(
                  MutableProgram(), s.m_ConstFor->m_Bounds[0], field.m_Type);
              !why.empty()) {
            std::string chain;
            for (const auto& step : instantiation_stack_) {
              chain +=
                  (chain.empty() ? " (instantiation chain: " : " -> ") + step;
            }
            if (!chain.empty()) {
              chain += ')';
            }
            std::string message = "variant '" + var.m_Name;
            message.append("' field '").append(field.m_Name).append("' of ");
            message.append(DisplayDiagnosticType(program_, parent_target));
            message.append(" does not satisfy `const for` bound '");
            message.append(s.m_ConstFor->m_Bounds[0].m_Name).append("': ");
            message.append(why).append(chain);
            Fail(request_unit_, "E0806", message, request_span_);
            return out;
          }
        }
        MetaScope scope;
        scope.kind = MetaScope::Kind::kVariantField;
        scope.var_symbol = s.m_Symbol;
        scope.param_name = s.m_ConstFor->m_ParamName;
        scope.target_type = parent_target;
        scope.enumeration = parent_enum;
        scope.variant_index = parent_variant_index;
        scope.field_index = i;
        scope.field_type = field.m_Type;
        scope.site_module = site_module;
        if (!s.m_ConstFor->m_Bounds.empty()) {
          scope.bound_param = s.m_ConstFor->m_Bounds[0];
        }
        meta_scopes_.push_back(std::move(scope));
        symbol_remaps_.emplace_back();
        out->m_Statements.push_back(Clone(*s.m_Body));
        symbol_remaps_.pop_back();
        meta_scopes_.pop_back();
      }
      return out;
    }
    if (s.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::MethodSig) {
      out->m_Symbol = -1;
      const MetaScope* parent =
          FindMetaScope(s.m_ConstFor->m_ParentVariantSymbol);
      if (!parent || parent->kind != MetaScope::Kind::kMethod ||
          !parent->method) {
        Fail(request_unit_, "E0805",
             "`m.match_fn*()` has no enclosing `meta::methods<T>()` iteration",
             s.m_Span);
        return out;
      }
      const MetaScope parent_copy = *parent;
      std::vector<Type> m_params;
      Type m_ret;
      std::shared_ptr<const InstanceCall> m_call;
      ResolveMetaMethodSig(parent_copy, m_params, m_ret, m_call);
      const size_t prefix_n = s.m_ConstFor->m_PrefixTypes.size();
      const size_t bounds_n = s.m_ConstFor->m_Bounds.size();
      if (bounds_n == 0) {
        return out;
      }
      const size_t trailing_n = bounds_n - 1;
      if (m_params.size() != prefix_n + trailing_n) {
        return out;
      }
      for (size_t k = 0; k < prefix_n; ++k) {
        if (Substitute(s.m_ConstFor->m_PrefixTypes[k]) != m_params[k]) {
          return out;
        }
      }
      if (!MethodCanBecomeFnPtr(*parent_copy.method, m_ret)) {
        Fail(request_unit_, "E0901",
             "method '" + parent_copy.method_short_name +
                 "' cannot become a function pointer",
             s.m_Span);
        return out;
      }
      auto build_chain = [&]() {
        std::string chain;
        for (const auto& step : instantiation_stack_) {
          chain += (chain.empty() ? " (instantiation chain: " : " -> ") + step;
        }
        if (!chain.empty()) {
          chain += ')';
        }
        return chain;
      };
      for (size_t j = 0; j < trailing_n; ++j) {
        if (!writable_program_) {
          RequestSerialBail();
          return out;
        }
        if (const auto why =
                const_for_bound_miss(MutableProgram(), s.m_ConstFor->m_Bounds[j],
                                     m_params[prefix_n + j]);
            !why.empty()) {
          std::string message =
              "method '" + parent_copy.method_short_name + "' parameter " +
              std::to_string(prefix_n + j) + " of " +
              DisplayDiagnosticType(program_, parent_copy.target_type) +
              " does not satisfy `const for` bound '" +
              s.m_ConstFor->m_Bounds[j].m_Name + "': " + why + build_chain();
          Fail(request_unit_, "E0806", message, request_span_);
          return out;
        }
      }
      if (!writable_program_) {
        RequestSerialBail();
        return out;
      }
      if (const auto why = const_for_bound_miss(
              MutableProgram(), s.m_ConstFor->m_Bounds.back(), m_ret);
          !why.empty()) {
        std::string message =
            "method '" + parent_copy.method_short_name + "' return type of " +
            DisplayDiagnosticType(program_, parent_copy.target_type) +
            " does not satisfy `const for` bound '" +
            s.m_ConstFor->m_Bounds.back().m_Name + "': " + why + build_chain();
        Fail(request_unit_, "E0806", message, request_span_);
        return out;
      }
      MetaScope scope;
      scope.kind = MetaScope::Kind::kMethodSig;
      scope.var_symbol = s.m_Symbol;
      scope.target_type = parent_copy.target_type;
      scope.structure = parent_copy.structure;
      scope.method = parent_copy.method;
      scope.method_index = parent_copy.method_index;
      scope.method_short_name = parent_copy.method_short_name;
      scope.method_unit = parent_copy.method_unit;
      scope.site_module = site_module;
      for (size_t j = 0; j < trailing_n; ++j) {
        scope.type_bindings.emplace_back(s.m_ConstFor->m_Bounds[j].m_Name,
                                         m_params[prefix_n + j]);
        scope.bound_params.push_back(s.m_ConstFor->m_Bounds[j]);
      }
      scope.type_bindings.emplace_back(s.m_ConstFor->m_Bounds.back().m_Name, m_ret);
      scope.bound_params.push_back(s.m_ConstFor->m_Bounds.back());
      meta_scopes_.push_back(std::move(scope));
      symbol_remaps_.emplace_back();
      const Type concrete_fn =
          Type::FunctionPointer(std::move(m_params), m_ret);
      const int f_sym = DeclareRemappedSymbol(s.m_Symbol);
      auto bind_stmt = MakeStmt();
      bind_stmt->m_Kind = Stmt::Kind::Binding;
      bind_stmt->m_Span = s.m_Span;
      bind_stmt->m_Name = s.m_Name;
      bind_stmt->m_Type = concrete_fn;
      bind_stmt->m_Symbol = f_sym;
      bind_stmt->m_Expr =
          MakeFunctionPointer(parent_copy, concrete_fn, m_call, s.m_Span);
      auto iter_block = MakeStmt();
      iter_block->m_Kind = Stmt::Kind::Block;
      iter_block->m_Span = s.m_Span;
      iter_block->m_Type = Type{"void"};
      iter_block->m_Statements.push_back(std::move(bind_stmt));
      iter_block->m_Statements.push_back(Clone(*s.m_Body));
      out->m_Statements.push_back(std::move(iter_block));
      symbol_remaps_.pop_back();
      meta_scopes_.pop_back();
      return out;
    }
    const Type target = Substitute(s.m_ConstFor->m_TargetType);
    if (!is_meta_record(program_, target)) {
      Fail(request_unit_, "E0102",
           "type " + DisplayDiagnosticType(program_, target) +
               " does not implement meta::Record (expected a `struct` or `c "
               "struct`)",
           s.m_Span);
      return out;
    }
    const Structure* st = FindStructure(target.m_Name);
    if (!st) {
      Fail(request_unit_, "E0102",
           "type " + DisplayDiagnosticType(program_, target) +
               " is not a concrete struct",
           s.m_Span);
      return out;
    }
    if (s.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::Methods) {
      const auto methods = meta_collect_methods(program_, *st, site_module);
      for (size_t i = 0; i < methods.size(); ++i) {
        MetaScope scope;
        scope.kind = MetaScope::Kind::kMethod;
        scope.var_symbol = s.m_Symbol;
        scope.target_type = target;
        scope.structure = st;
        scope.method = methods[i].fn;
        scope.method_index = i;
        scope.method_short_name = methods[i].short_name;
        scope.method_unit = methods[i].unit_index;
        scope.site_module = site_module;
        meta_scopes_.push_back(std::move(scope));
        symbol_remaps_.emplace_back();
        out->m_Statements.push_back(Clone(*s.m_Body));
        symbol_remaps_.pop_back();
        meta_scopes_.pop_back();
      }
      return out;
    }
    for (size_t i = 0; i < st->m_Fields.size(); ++i) {
      const Field& field = st->m_Fields[i];
      if (!meta_field_visible(*st, field, site_module)) {
        continue;
      }
      if (!s.m_ConstFor->m_Bounds.empty()) {
        if (!writable_program_) {
          RequestSerialBail();
          return out;
        }
        if (const auto why = const_for_bound_miss(
                MutableProgram(), s.m_ConstFor->m_Bounds[0], field.m_Type);
            !why.empty()) {
          std::string chain;
          for (const auto& step : instantiation_stack_) {
            chain +=
                (chain.empty() ? " (instantiation chain: " : " -> ") + step;
          }
          if (!chain.empty()) {
            chain += ')';
          }
          std::string message = "field '" + field.m_Name;
          message.append("' of ").append(
              DisplayDiagnosticType(program_, target));
          message.append(" does not satisfy `const for` bound '");
          message.append(s.m_ConstFor->m_Bounds[0].m_Name).append("': ");
          message.append(why).append(chain);
          Fail(request_unit_, "E0806", message, request_span_);
          return out;
        }
      }
      MetaScope scope;
      scope.kind = MetaScope::Kind::kStructField;
      scope.var_symbol = s.m_Symbol;
      scope.param_name = s.m_ConstFor->m_ParamName;
      scope.target_type = target;
      scope.structure = st;
      scope.field_index = i;
      scope.field_type = field.m_Type;
      scope.site_module = site_module;
      if (!s.m_ConstFor->m_Bounds.empty()) {
        scope.bound_param = s.m_ConstFor->m_Bounds[0];
      }
      meta_scopes_.push_back(std::move(scope));
      symbol_remaps_.emplace_back();
      out->m_Statements.push_back(Clone(*s.m_Body));
      symbol_remaps_.pop_back();
      meta_scopes_.pop_back();
    }
    return out;
  }
  E precloned_cond;
  if (!meta_scopes_.empty() && (s.m_Kind == Stmt::Kind::If || s.m_Kind == Stmt::Kind::IfLet) &&
      s.m_Condition) {
    precloned_cond = Clone(*s.m_Condition);
    if (s.m_Kind == Stmt::Kind::If && precloned_cond) {
      if (const auto b = EvalMetaConstBool(*precloned_cond)) {
        if (!*b) {
          if (s.m_Otherwise) {
            return Clone(*s.m_Otherwise);
          }
        } else if (s.m_Body) {
          return Clone(*s.m_Body);
        }
        auto empty = MakeStmt();
        empty->m_Kind = Stmt::Kind::Block;
        empty->m_Span = s.m_Span;
        empty->m_Type = Type{"void"};
        return empty;
      }
    }
    if (s.m_Kind == Stmt::Kind::IfLet && precloned_cond &&
        precloned_cond->m_Kind == Expr::Kind::Null) {
      if (s.m_Otherwise) {
        return Clone(*s.m_Otherwise);
      }
      auto empty = MakeStmt();
      empty->m_Kind = Stmt::Kind::Block;
      empty->m_Span = s.m_Span;
      empty->m_Type = Type{"void"};
      return empty;
    }
  }
  auto c = MakeStmt();
  c->m_Kind = s.m_Kind;
  c->m_Span = s.m_Span;
  c->m_Name = s.m_Name;
  c->m_Op = s.m_Op;
  c->m_Label = s.m_Label;
  c->m_LoopDepth = s.m_LoopDepth;
  c->m_MutableBinding = s.m_MutableBinding;
  c->m_UnsafeBlock = s.m_UnsafeBlock;
  c->m_RangeFor = s.m_RangeFor;
  c->m_ForIn = s.m_ForIn;
  c->m_ForExclusive = s.m_ForExclusive;
  c->m_ForEnumerate = s.m_ForEnumerate;
  c->m_DestructurePart = s.m_DestructurePart;
  c->m_DestructureEnd = s.m_DestructureEnd;
  c->m_ConsumeSelf = s.m_ConsumeSelf;
  c->m_AsyncLet = s.m_AsyncLet;
  if (s.m_Destructure) {
    auto pat = std::make_shared<Stmt::Destructure>(*s.m_Destructure);
    pat->m_Type = Substitute(pat->m_Type);
    c->m_Destructure = std::move(pat);
  }
  c->m_ConstFor = s.m_ConstFor;
  c->m_ValueFirst = s.m_ValueFirst;
  if (s.m_Annotation) {
    c->m_Annotation = Substitute(*s.m_Annotation);
  }
  c->m_Type = Substitute(s.m_Type);
  c->m_Symbol = (s.m_Kind == Stmt::Kind::Binding || s.m_Kind == Stmt::Kind::IfLet)
                  ? DeclareRemappedSymbol(s.m_Symbol)
                  : s.m_Symbol;
  c->m_Expr = s.m_Expr ? Clone(*s.m_Expr) : nullptr;
  c->m_Condition = precloned_cond ? std::move(precloned_cond)
                                : (s.m_Condition ? Clone(*s.m_Condition) : nullptr);
  if (s.m_Place) {
    preserve_place_ = (s.m_Kind == Stmt::Kind::Assign);
    c->m_Place = Clone(*s.m_Place);
    preserve_place_ = false;
  }
  const bool surrounding_unsafe = in_unsafe_block_;
  in_unsafe_block_ = in_unsafe_block_ || s.m_UnsafeBlock;
  for (const auto& child : s.m_Statements) {
    c->m_Statements.push_back(Clone(*child));
  }
  in_unsafe_block_ = surrounding_unsafe;
  if (s.m_Body) {
    bool bound_const_struct = false;
    std::optional<const Expr*> prev_binding;
    if (s.m_Kind == Stmt::Kind::IfLet && !s.m_MutableBinding && c->m_Condition &&
        c->m_Condition->m_Kind == Expr::Kind::Present &&
        !c->m_Condition->m_Type.Reference() && c->m_Condition->m_Args.size() == 1 &&
        c->m_Condition->m_Args[0]->m_Kind == Expr::Kind::Initializer) {
      if (const auto prev = const_struct_bindings_.find(c->m_Symbol);
          prev != const_struct_bindings_.end()) {
        prev_binding = prev->second;
      }
      const_struct_bindings_[c->m_Symbol] = c->m_Condition->m_Args[0].Get();
      bound_const_struct = true;
    }
    c->m_Body = Clone(*s.m_Body);
    if (bound_const_struct) {
      if (prev_binding) {
        const_struct_bindings_[c->m_Symbol] = *prev_binding;
      } else {
        const_struct_bindings_.erase(c->m_Symbol);
      }
    }
  }
  c->m_Otherwise = s.m_Otherwise ? Clone(*s.m_Otherwise) : nullptr;
  c->m_Init = s.m_Init ? Clone(*s.m_Init) : nullptr;
  c->m_Increment = s.m_Increment ? Clone(*s.m_Increment) : nullptr;
  return c;
}

}  // namespace Agni
