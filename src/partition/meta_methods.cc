#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "codegen/cgu.hpp"
#include "const_eval.hpp"
#include "diagnostic_render.hpp"
#include "ir/data_layout.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/link_name.h"
#include "model/program.h"
#include "model/storage_layout.h"
#include "model/type.h"
#include "model/type_encoding.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "partition/instance_queries.h"
#include "partition/instantiator.h"
#include "sema/associated_types.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/span.h"

namespace crux {

void Instantiator::ResolveMetaMethodSig(
    const MetaScope& scope, std::vector<Type>& out_params, Type& out_ret,
    std::shared_ptr<const InstanceCall>& out_call) {
  const Function* m = scope.method;
  const std::vector<Type>* owner_args =
      (scope.structure && scope.structure->instance_of &&
       !scope.structure->instance_args.empty())
          ? &scope.structure->instance_args
          : nullptr;
  out_params.clear();
  out_params.reserve(m->parameters.size());
  for (const auto& p : m->parameters) {
    out_params.push_back(owner_args ? SubstituteIn(p.type, m, owner_args, false)
                                    : p.type);
  }
  out_ret =
      owner_args ? SubstituteIn(m->result, m, owner_args, false) : m->result;
  if (!m->generics.empty() && owner_args) {
    auto c = std::make_shared<InstanceCall>();
    c->generic = m;
    c->args = *owner_args;
    out_call = std::move(c);
  } else {
    out_call.reset();
  }
}

E Instantiator::MakeFunctionPointer(
    const MetaScope& scope, const Type& fn_ptr_type,
    const std::shared_ptr<const InstanceCall>& call, Span span) {
  auto fn_expr = make_expr();
  fn_expr->kind = Expr::Name;
  fn_expr->span = span;
  fn_expr->text = scope.method_short_name;
  fn_expr->type = fn_ptr_type;
  fn_expr->symbol = -1;
  fn_expr->dyn_slot = Expr::fn_pointer_slot;
  if (call) {
    fn_expr->link_name =
        instance_link_name(call->generic->link_name, call->args);
    fn_expr->instance_call = call;
    QueueCallee(call, span);
  } else {
    fn_expr->link_name = scope.method->link_name;
    NoteCallee(fn_expr->link_name);
  }
  return fn_expr;
}

bool Instantiator::MethodCanBecomeFnPtr(const Function& fn,
                                        const Type& ret) const {
  if (fn.unsafe_function || fn.store_into || fn.borrow_source ||
      ret.contains_borrow() ||
      std::ranges::find(fn.replaces_parameters, true) !=
          fn.replaces_parameters.end()) {
    return false;
  }
  return true;
}

E Instantiator::RewriteMetaMethodCall(const Expr& e, const std::string& method,
                                      const MetaScope& scope) {
  const Function* m = scope.method;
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
  if (method == "Method.name") {
    auto s = make_expr();
    s->kind = Expr::Integer;
    s->literal = Expr::Literal::Text;
    s->span = e.span;
    s->text = scope.method_short_name;
    s->type = Substitute(e.type);
    return s;
  }
  if (method == "Method.index") {
    return make_usize(scope.method_index);
  }
  if (method == "Method.arity") {
    return make_usize(m->parameters.size());
  }
  if (method == "Method.has_receiver") {
    return make_bool(m->receiver);
  }
  if (method == "Method.has") {
    const Type ann = Substitute(e.instance_call->args[1]);
    const bool found =
        std::ranges::any_of(m->user_annotations, [&](const UserAnnotation& ua) {
          return ua.resolved_struct == ann.name.str();
        });
    return make_bool(found);
  }
  if (method == "Method.annotation") {
    const Type ann = Substitute(e.instance_call->args[1]);
    const Type opt_type = Substitute(e.type);
    for (const auto& ua : m->user_annotations) {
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
  // Method.as_fn<F>(): F?
  const Type want_fn = Substitute(e.instance_call->args[1]);
  const Type opt_type = Substitute(e.type);
  std::vector<Type> params;
  Type ret;
  std::shared_ptr<const InstanceCall> call;
  ResolveMetaMethodSig(scope, params, ret, call);
  const Type actual_fn = Type::function_pointer(std::move(params), ret);
  if (want_fn.form == Type::FnPointer && actual_fn == want_fn &&
      MethodCanBecomeFnPtr(*m, ret)) {
    auto p = make_expr();
    p->kind = Expr::Present;
    p->span = e.span;
    p->type = opt_type;
    p->args.push_back(MakeFunctionPointer(scope, actual_fn, call, e.span));
    return p;
  }
  auto n = make_expr();
  n->kind = Expr::Null;
  n->span = e.span;
  n->type = opt_type;
  return n;
}

void Instantiator::CheckDeferredAssert(const Expr& e) {
  if (memo_bail_on_write_) {
    throw MemoNeedsSerial{};
  }
  struct ConcreteGuard {
    bool& flag;
    bool saved;
    ~ConcreteGuard() { flag = saved; }
  } concrete_guard{expanding_concrete_, expanding_concrete_};
  expanding_concrete_ = true;
  const E condition = Clone(*e.args[0]);
  const const_eval::Generics hooks{
      [this](const Function& f, const std::vector<Type>& args, const Type& t) {
        return substitute_type_params(const_cast<Program&>(program_),
                                      f.generics, args, t);
      },
      [this](const std::string& query, const Type& t) -> std::optional<Wide> {
        if (t.name == "void" ||
            (t.form == Type::Array && t.length == Type::unsized) ||
            !CanQueryStorageLayout(program_, t)) {
          return std::nullopt;
        }
        const StorageLayout lay = storage_layout(program_, t);
        return Wide(query == "size_of" ? lay.size : lay.align);
      },
      &program_,
      current_unit_ < program_.units.size()
          ? program_.units[current_unit_]->module.name
          : std::string{}};
  const auto outcome = const_eval::expression(
      *condition,
      [this](const Expr& call) {
        return const_callee_of(program_, call, false);
      },
      &hooks);
  std::string where = "in instance '";
  if (generic_) {
    where += generic_->name;
    if (arguments_ && !arguments_->empty()) {
      where += '<';
      for (size_t i = 0; i < arguments_->size(); ++i) {
        where += (i ? ", " : "") +
                 display_diagnostic_type(program_, (*arguments_)[i]);
      }
      where += '>';
    }
  }
  where += '\'';
  const std::string message = e.args[1] ? e.args[1]->text : std::string();
  if (!outcome.error.empty() || !outcome.value) {
    Fail(root_request_.second, "E0835",
         where + ": static_assert condition is not a constant: " + message,
         root_request_.first);
  }
  if (*outcome.value == 0) {
    Fail(root_request_.second, "E0835",
         where + ": static_assert failed: " + message, root_request_.first);
  }
}

}  // namespace crux
