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
#include "sema/associated_types.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/Span.hpp"

namespace Agni {

namespace {
static std::optional<bool> EvalMetaConstBool(const Expr& e) {
  if (e.kind == Expr::Boolean && e.constant) {
    return *e.constant != 0;
  }
  if (e.kind == Expr::Unary && e.text == "!" && e.args.size() == 1 &&
      e.args[0]) {
    if (const auto inner = EvalMetaConstBool(*e.args[0])) {
      return !*inner;
    }
    return std::nullopt;
  }
  if (e.kind == Expr::Binary && e.args.size() == 2 && e.args[0] && e.args[1]) {
    if (e.text == "&&") {
      const auto l = EvalMetaConstBool(*e.args[0]);
      if (l && !*l) {
        return false;
      }
      const auto r = EvalMetaConstBool(*e.args[1]);
      if (l && r) {
        return *l && *r;
      }
      return std::nullopt;
    }
    if (e.text == "||") {
      const auto l = EvalMetaConstBool(*e.args[0]);
      if (l && *l) {
        return true;
      }
      const auto r = EvalMetaConstBool(*e.args[1]);
      if (l && r) {
        return *l || *r;
      }
      return std::nullopt;
    }
    const auto is_int_or_bool = [](const Expr& x) {
      return (x.kind == Expr::Integer || x.kind == Expr::Boolean) && x.constant;
    };
    if (is_int_or_bool(*e.args[0]) && is_int_or_bool(*e.args[1])) {
      const Wide& l = *e.args[0]->constant;
      const Wide& r = *e.args[1]->constant;
      if (e.text == "==") {
        return l == r;
      }
      if (e.text == "!=") {
        return l != r;
      }
      if (e.text == "<") {
        return l < r;
      }
      if (e.text == "<=") {
        return l <= r;
      }
      if (e.text == ">") {
        return l > r;
      }
      if (e.text == ">=") {
        return l >= r;
      }
    }
  }
  return std::nullopt;
}
}  // namespace
S Instantiator::Clone(const Stmt& s) {
  if (Bailed()) {
    return make_stmt();
  }
  if (s.kind == Stmt::ConstFor && s.const_for && s.body) {
    const std::string& site_module = program_.units[current_unit_]->module.name;
    auto out = make_stmt();
    out->kind = Stmt::ConstFor;
    out->span = s.span;
    out->name = s.name;
    out->label = s.label;
    out->type = Type{"void"};
    out->symbol = s.symbol;
    if (s.const_for->kind == Stmt::ConstForInfo::Kind::Variants) {
      const Type target = Substitute(s.const_for->target_type);
      if (!is_meta_enum(program_, target)) {
        Fail(request_unit_, "E0102",
             "type " + display_diagnostic_type(program_, target) +
                 " does not implement meta::Enum (expected an `enum`)",
             s.span);
        return out;
      }
      const Enumeration* en = FindEnumeration(target.name);
      if (!en) {
        Fail(request_unit_, "E0102",
             "type " + display_diagnostic_type(program_, target) +
                 " is not a concrete enum",
             s.span);
        return out;
      }
      for (size_t i = 0; i < en->variants.size(); ++i) {
        if (en->variants[i].inactive) {
          continue;
        }
        MetaScope scope;
        scope.kind = MetaScope::Kind::kVariant;
        scope.var_symbol = s.symbol;
        scope.target_type = target;
        scope.enumeration = en;
        scope.variant_index = i;
        scope.site_module = site_module;
        meta_scopes_.push_back(std::move(scope));
        symbol_remaps_.emplace_back();
        out->statements.push_back(Clone(*s.body));
        symbol_remaps_.pop_back();
        meta_scopes_.pop_back();
      }
      return out;
    }
    if (s.const_for->kind == Stmt::ConstForInfo::Kind::VariantFields) {
      const MetaScope* parent =
          FindMetaScope(s.const_for->parent_variant_symbol);
      if (!parent || parent->kind != MetaScope::Kind::kVariant ||
          !parent->enumeration) {
        Fail(request_unit_, "E0805",
             "`v.fields()` has no enclosing `meta::variants<E>()` iteration",
             s.span);
        return out;
      }
      const Enumeration* parent_enum = parent->enumeration;
      const size_t parent_variant_index = parent->variant_index;
      const Type parent_target = parent->target_type;
      const Variant& var = parent_enum->variants[parent_variant_index];
      for (size_t i = 0; i < var.fields.size(); ++i) {
        const Field& field = var.fields[i];
        if (!s.const_for->bounds.empty()) {
          if (!writable_program_) {
            RequestSerialBail();
            return out;
          }
          if (const auto why = const_for_bound_miss(
                  MutableProgram(), s.const_for->bounds[0], field.type);
              !why.empty()) {
            std::string chain;
            for (const auto& step : instantiation_stack_) {
              chain +=
                  (chain.empty() ? " (instantiation chain: " : " -> ") + step;
            }
            if (!chain.empty()) {
              chain += ')';
            }
            std::string message = "variant '" + var.name;
            message.append("' field '").append(field.name).append("' of ");
            message.append(display_diagnostic_type(program_, parent_target));
            message.append(" does not satisfy `const for` bound '");
            message.append(s.const_for->bounds[0].name).append("': ");
            message.append(why).append(chain);
            Fail(request_unit_, "E0806", message, request_span_);
            return out;
          }
        }
        MetaScope scope;
        scope.kind = MetaScope::Kind::kVariantField;
        scope.var_symbol = s.symbol;
        scope.param_name = s.const_for->param_name;
        scope.target_type = parent_target;
        scope.enumeration = parent_enum;
        scope.variant_index = parent_variant_index;
        scope.field_index = i;
        scope.field_type = field.type;
        scope.site_module = site_module;
        if (!s.const_for->bounds.empty()) {
          scope.bound_param = s.const_for->bounds[0];
        }
        meta_scopes_.push_back(std::move(scope));
        symbol_remaps_.emplace_back();
        out->statements.push_back(Clone(*s.body));
        symbol_remaps_.pop_back();
        meta_scopes_.pop_back();
      }
      return out;
    }
    if (s.const_for->kind == Stmt::ConstForInfo::Kind::MethodSig) {
      out->symbol = -1;
      const MetaScope* parent =
          FindMetaScope(s.const_for->parent_variant_symbol);
      if (!parent || parent->kind != MetaScope::Kind::kMethod ||
          !parent->method) {
        Fail(request_unit_, "E0805",
             "`m.match_fn*()` has no enclosing `meta::methods<T>()` iteration",
             s.span);
        return out;
      }
      const MetaScope parent_copy = *parent;
      std::vector<Type> m_params;
      Type m_ret;
      std::shared_ptr<const InstanceCall> m_call;
      ResolveMetaMethodSig(parent_copy, m_params, m_ret, m_call);
      const size_t prefix_n = s.const_for->prefix_types.size();
      const size_t bounds_n = s.const_for->bounds.size();
      if (bounds_n == 0) {
        return out;
      }
      const size_t trailing_n = bounds_n - 1;
      if (m_params.size() != prefix_n + trailing_n) {
        return out;
      }
      for (size_t k = 0; k < prefix_n; ++k) {
        if (Substitute(s.const_for->prefix_types[k]) != m_params[k]) {
          return out;
        }
      }
      if (!MethodCanBecomeFnPtr(*parent_copy.method, m_ret)) {
        Fail(request_unit_, "E0901",
             "method '" + parent_copy.method_short_name +
                 "' cannot become a function pointer",
             s.span);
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
                const_for_bound_miss(MutableProgram(), s.const_for->bounds[j],
                                     m_params[prefix_n + j]);
            !why.empty()) {
          std::string message =
              "method '" + parent_copy.method_short_name + "' parameter " +
              std::to_string(prefix_n + j) + " of " +
              display_diagnostic_type(program_, parent_copy.target_type) +
              " does not satisfy `const for` bound '" +
              s.const_for->bounds[j].name + "': " + why + build_chain();
          Fail(request_unit_, "E0806", message, request_span_);
          return out;
        }
      }
      if (!writable_program_) {
        RequestSerialBail();
        return out;
      }
      if (const auto why = const_for_bound_miss(
              MutableProgram(), s.const_for->bounds.back(), m_ret);
          !why.empty()) {
        std::string message =
            "method '" + parent_copy.method_short_name + "' return type of " +
            display_diagnostic_type(program_, parent_copy.target_type) +
            " does not satisfy `const for` bound '" +
            s.const_for->bounds.back().name + "': " + why + build_chain();
        Fail(request_unit_, "E0806", message, request_span_);
        return out;
      }
      MetaScope scope;
      scope.kind = MetaScope::Kind::kMethodSig;
      scope.var_symbol = s.symbol;
      scope.target_type = parent_copy.target_type;
      scope.structure = parent_copy.structure;
      scope.method = parent_copy.method;
      scope.method_index = parent_copy.method_index;
      scope.method_short_name = parent_copy.method_short_name;
      scope.method_unit = parent_copy.method_unit;
      scope.site_module = site_module;
      for (size_t j = 0; j < trailing_n; ++j) {
        scope.type_bindings.emplace_back(s.const_for->bounds[j].name,
                                         m_params[prefix_n + j]);
        scope.bound_params.push_back(s.const_for->bounds[j]);
      }
      scope.type_bindings.emplace_back(s.const_for->bounds.back().name, m_ret);
      scope.bound_params.push_back(s.const_for->bounds.back());
      meta_scopes_.push_back(std::move(scope));
      symbol_remaps_.emplace_back();
      const Type concrete_fn =
          Type::function_pointer(std::move(m_params), m_ret);
      const int f_sym = DeclareRemappedSymbol(s.symbol);
      auto bind_stmt = make_stmt();
      bind_stmt->kind = Stmt::Binding;
      bind_stmt->span = s.span;
      bind_stmt->name = s.name;
      bind_stmt->type = concrete_fn;
      bind_stmt->symbol = f_sym;
      bind_stmt->expr =
          MakeFunctionPointer(parent_copy, concrete_fn, m_call, s.span);
      auto iter_block = make_stmt();
      iter_block->kind = Stmt::Block;
      iter_block->span = s.span;
      iter_block->type = Type{"void"};
      iter_block->statements.push_back(std::move(bind_stmt));
      iter_block->statements.push_back(Clone(*s.body));
      out->statements.push_back(std::move(iter_block));
      symbol_remaps_.pop_back();
      meta_scopes_.pop_back();
      return out;
    }
    const Type target = Substitute(s.const_for->target_type);
    if (!is_meta_record(program_, target)) {
      Fail(request_unit_, "E0102",
           "type " + display_diagnostic_type(program_, target) +
               " does not implement meta::Record (expected a `struct` or `c "
               "struct`)",
           s.span);
      return out;
    }
    const Structure* st = FindStructure(target.name);
    if (!st) {
      Fail(request_unit_, "E0102",
           "type " + display_diagnostic_type(program_, target) +
               " is not a concrete struct",
           s.span);
      return out;
    }
    if (s.const_for->kind == Stmt::ConstForInfo::Kind::Methods) {
      const auto methods = meta_collect_methods(program_, *st, site_module);
      for (size_t i = 0; i < methods.size(); ++i) {
        MetaScope scope;
        scope.kind = MetaScope::Kind::kMethod;
        scope.var_symbol = s.symbol;
        scope.target_type = target;
        scope.structure = st;
        scope.method = methods[i].fn;
        scope.method_index = i;
        scope.method_short_name = methods[i].short_name;
        scope.method_unit = methods[i].unit_index;
        scope.site_module = site_module;
        meta_scopes_.push_back(std::move(scope));
        symbol_remaps_.emplace_back();
        out->statements.push_back(Clone(*s.body));
        symbol_remaps_.pop_back();
        meta_scopes_.pop_back();
      }
      return out;
    }
    for (size_t i = 0; i < st->fields.size(); ++i) {
      const Field& field = st->fields[i];
      if (!meta_field_visible(*st, field, site_module)) {
        continue;
      }
      if (!s.const_for->bounds.empty()) {
        if (!writable_program_) {
          RequestSerialBail();
          return out;
        }
        if (const auto why = const_for_bound_miss(
                MutableProgram(), s.const_for->bounds[0], field.type);
            !why.empty()) {
          std::string chain;
          for (const auto& step : instantiation_stack_) {
            chain +=
                (chain.empty() ? " (instantiation chain: " : " -> ") + step;
          }
          if (!chain.empty()) {
            chain += ')';
          }
          std::string message = "field '" + field.name;
          message.append("' of ").append(
              display_diagnostic_type(program_, target));
          message.append(" does not satisfy `const for` bound '");
          message.append(s.const_for->bounds[0].name).append("': ");
          message.append(why).append(chain);
          Fail(request_unit_, "E0806", message, request_span_);
          return out;
        }
      }
      MetaScope scope;
      scope.kind = MetaScope::Kind::kStructField;
      scope.var_symbol = s.symbol;
      scope.param_name = s.const_for->param_name;
      scope.target_type = target;
      scope.structure = st;
      scope.field_index = i;
      scope.field_type = field.type;
      scope.site_module = site_module;
      if (!s.const_for->bounds.empty()) {
        scope.bound_param = s.const_for->bounds[0];
      }
      meta_scopes_.push_back(std::move(scope));
      symbol_remaps_.emplace_back();
      out->statements.push_back(Clone(*s.body));
      symbol_remaps_.pop_back();
      meta_scopes_.pop_back();
    }
    return out;
  }
  E precloned_cond;
  if (!meta_scopes_.empty() && (s.kind == Stmt::If || s.kind == Stmt::IfLet) &&
      s.condition) {
    precloned_cond = Clone(*s.condition);
    if (s.kind == Stmt::If && precloned_cond) {
      if (const auto b = EvalMetaConstBool(*precloned_cond)) {
        if (!*b) {
          if (s.otherwise) {
            return Clone(*s.otherwise);
          }
        } else if (s.body) {
          return Clone(*s.body);
        }
        auto empty = make_stmt();
        empty->kind = Stmt::Block;
        empty->span = s.span;
        empty->type = Type{"void"};
        return empty;
      }
    }
    if (s.kind == Stmt::IfLet && precloned_cond &&
        precloned_cond->kind == Expr::Null) {
      if (s.otherwise) {
        return Clone(*s.otherwise);
      }
      auto empty = make_stmt();
      empty->kind = Stmt::Block;
      empty->span = s.span;
      empty->type = Type{"void"};
      return empty;
    }
  }
  auto c = make_stmt();
  c->kind = s.kind;
  c->span = s.span;
  c->name = s.name;
  c->op = s.op;
  c->label = s.label;
  c->loop_depth = s.loop_depth;
  c->mutable_binding = s.mutable_binding;
  c->unsafe_block = s.unsafe_block;
  c->range_for = s.range_for;
  c->for_in = s.for_in;
  c->for_exclusive = s.for_exclusive;
  c->for_enumerate = s.for_enumerate;
  c->destructure_part = s.destructure_part;
  c->destructure_end = s.destructure_end;
  c->consume_self = s.consume_self;
  c->async_let = s.async_let;
  if (s.destructure) {
    auto pat = std::make_shared<Stmt::Destructure>(*s.destructure);
    pat->type = Substitute(pat->type);
    c->destructure = std::move(pat);
  }
  c->const_for = s.const_for;
  c->value_first = s.value_first;
  if (s.annotation) {
    c->annotation = Substitute(*s.annotation);
  }
  c->type = Substitute(s.type);
  c->symbol = (s.kind == Stmt::Binding || s.kind == Stmt::IfLet)
                  ? DeclareRemappedSymbol(s.symbol)
                  : s.symbol;
  c->expr = s.expr ? Clone(*s.expr) : nullptr;
  c->condition = precloned_cond ? std::move(precloned_cond)
                                : (s.condition ? Clone(*s.condition) : nullptr);
  if (s.place) {
    preserve_place_ = (s.kind == Stmt::Assign);
    c->place = Clone(*s.place);
    preserve_place_ = false;
  }
  const bool surrounding_unsafe = in_unsafe_block_;
  in_unsafe_block_ = in_unsafe_block_ || s.unsafe_block;
  for (const auto& child : s.statements) {
    c->statements.push_back(Clone(*child));
  }
  in_unsafe_block_ = surrounding_unsafe;
  if (s.body) {
    bool bound_const_struct = false;
    std::optional<const Expr*> prev_binding;
    if (s.kind == Stmt::IfLet && !s.mutable_binding && c->condition &&
        c->condition->kind == Expr::Present &&
        !c->condition->type.reference() && c->condition->args.size() == 1 &&
        c->condition->args[0]->kind == Expr::Initializer) {
      if (const auto prev = const_struct_bindings_.find(c->symbol);
          prev != const_struct_bindings_.end()) {
        prev_binding = prev->second;
      }
      const_struct_bindings_[c->symbol] = c->condition->args[0].get();
      bound_const_struct = true;
    }
    c->body = Clone(*s.body);
    if (bound_const_struct) {
      if (prev_binding) {
        const_struct_bindings_[c->symbol] = *prev_binding;
      } else {
        const_struct_bindings_.erase(c->symbol);
      }
    }
  }
  c->otherwise = s.otherwise ? Clone(*s.otherwise) : nullptr;
  c->init = s.init ? Clone(*s.init) : nullptr;
  c->increment = s.increment ? Clone(*s.increment) : nullptr;
  return c;
}

}  // namespace Agni
