#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "const_eval.hpp"
#include "ir/data_layout.h"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/instance_queries.h"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni {

void Instantiator::ResolveMetaMethodSig(
    const MetaScope& scope, std::vector<Type>& out_params, Type& out_ret,
    std::shared_ptr<const InstanceCall>& out_call) {
  const Function* m = scope.method;
  const std::vector<Type>* owner_args =
      (scope.structure && scope.structure->m_InstanceOf &&
       !scope.structure->m_InstanceArgs.empty())
          ? &scope.structure->m_InstanceArgs
          : nullptr;
  out_params.clear();
  out_params.reserve(m->m_Parameters.size());
  for (const auto& p : m->m_Parameters) {
    out_params.push_back(owner_args ? SubstituteIn(p.m_Type, m, owner_args, false)
                                    : p.m_Type);
  }
  out_ret =
      owner_args ? SubstituteIn(m->m_Result, m, owner_args, false) : m->m_Result;
  if (!m->m_Generics.empty() && owner_args) {
    auto c = std::make_shared<InstanceCall>();
    c->m_Generic = m;
    c->m_Args = *owner_args;
    out_call = std::move(c);
  } else {
    out_call.reset();
  }
}

E Instantiator::MakeFunctionPointer(
    const MetaScope& scope, const Type& fn_ptr_type,
    const std::shared_ptr<const InstanceCall>& call, Span span) {
  auto fn_expr = MakeExpr();
  fn_expr->m_Kind = Expr::Kind::Name;
  fn_expr->m_Span = span;
  fn_expr->m_Text = scope.method_short_name;
  fn_expr->m_Type = fn_ptr_type;
  fn_expr->m_Symbol = -1;
  fn_expr->m_DynSlot = Expr::k_FnPointerSlot;
  if (call) {
    fn_expr->m_LinkName =
        InstanceLinkName(call->m_Generic->m_LinkName, call->m_Args);
    fn_expr->m_InstanceCall = call;
    QueueCallee(call, span);
  } else {
    fn_expr->m_LinkName = scope.method->m_LinkName;
    NoteCallee(fn_expr->m_LinkName);
  }
  return fn_expr;
}

bool Instantiator::MethodCanBecomeFnPtr(const Function& fn,
                                        const Type& ret) const {
  if (fn.m_UnsafeFunction || fn.m_StoreInto || fn.m_BorrowSource ||
      ret.ContainsBorrow() ||
      std::ranges::find(fn.m_ReplacesParameters, true) !=
          fn.m_ReplacesParameters.end()) {
    return false;
  }
  return true;
}

E Instantiator::RewriteMetaMethodCall(const Expr& e, const std::string& method,
                                      const MetaScope& scope) {
  const Function* m = scope.method;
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
  if (method == "Method.name") {
    auto s = MakeExpr();
    s->m_Kind = Expr::Kind::Integer;
    s->m_Literal = Expr::Literal::Text;
    s->m_Span = e.m_Span;
    s->m_Text = scope.method_short_name;
    s->m_Type = Substitute(e.m_Type);
    return s;
  }
  if (method == "Method.index") {
    return make_usize(scope.method_index);
  }
  if (method == "Method.arity") {
    return make_usize(m->m_Parameters.size());
  }
  if (method == "Method.has_receiver") {
    return make_bool(m->m_Receiver);
  }
  if (method == "Method.has") {
    const Type ann = Substitute(e.m_InstanceCall->m_Args[1]);
    const bool found =
        std::ranges::any_of(m->m_UserAnnotations, [&](const UserAnnotation& ua) {
          return ua.m_ResolvedStruct == ann.m_Name.Str();
        });
    return make_bool(found);
  }
  if (method == "Method.annotation") {
    const Type ann = Substitute(e.m_InstanceCall->m_Args[1]);
    const Type opt_type = Substitute(e.m_Type);
    for (const auto& ua : m->m_UserAnnotations) {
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
  // Method.as_fn<F>(): F?
  const Type want_fn = Substitute(e.m_InstanceCall->m_Args[1]);
  const Type opt_type = Substitute(e.m_Type);
  std::vector<Type> params;
  Type ret;
  std::shared_ptr<const InstanceCall> call;
  ResolveMetaMethodSig(scope, params, ret, call);
  const Type actual_fn = Type::FunctionPointer(std::move(params), ret);
  if (want_fn.m_Form == Type::Form::FnPointer && actual_fn == want_fn &&
      MethodCanBecomeFnPtr(*m, ret)) {
    auto p = MakeExpr();
    p->m_Kind = Expr::Kind::Present;
    p->m_Span = e.m_Span;
    p->m_Type = opt_type;
    p->m_Args.push_back(MakeFunctionPointer(scope, actual_fn, call, e.m_Span));
    return p;
  }
  auto n = MakeExpr();
  n->m_Kind = Expr::Kind::Null;
  n->m_Span = e.m_Span;
  n->m_Type = opt_type;
  return n;
}

void Instantiator::CheckDeferredAssert(const Expr& e) {
  if (!writable_program_) {
    RequestSerialBail();
    return;
  }
  struct ConcreteGuard {
    bool& flag;
    bool saved;
    ~ConcreteGuard() { flag = saved; }
  } concrete_guard{expanding_concrete_, expanding_concrete_};
  expanding_concrete_ = true;
  const E condition = Clone(*e.m_Args[0]);
  const const_eval::Generics hooks{
      [this](const Function& f, const std::vector<Type>& args, const Type& t) {
        return substitute_type_params(MutableProgram(), f.m_Generics, args, t);
      },
      [this](const std::string& query, const Type& t) -> std::optional<Wide> {
        if (t.m_Name == "void" ||
            (t.m_Form == Type::Form::Array && t.m_Length == Type::k_Unsized) ||
            !CanQueryStorageLayout(program_, t)) {
          return std::nullopt;
        }
        const StorageLayout lay = storage_layout(program_, t);
        return Wide(query == "size_of" ? lay.m_Size : lay.m_Align);
      },
      &program_,
      current_unit_ < program_.m_Units.size()
          ? program_.m_Units[current_unit_]->m_Module.m_Name
          : std::string{}};
  const auto outcome = const_eval::expression(
      *condition,
      [this](const Expr& call) {
        return const_callee_of(program_, call, false);
      },
      &hooks);
  std::string where = "in instance '";
  if (generic_) {
    where += generic_->m_Name;
    if (arguments_ && !arguments_->empty()) {
      where += '<';
      for (size_t i = 0; i < arguments_->size(); ++i) {
        where += (i ? ", " : "") +
                 DisplayDiagnosticType(program_, (*arguments_)[i]);
      }
      where += '>';
    }
  }
  where += '\'';
  const std::string message = e.m_Args[1] ? e.m_Args[1]->m_Text : std::string();
  if (!outcome.error.empty() || !outcome.value) {
    Fail(root_request_.second, "E0835",
         where + ": static_assert condition is not a constant: " + message,
         root_request_.first);
    return;
  }
  if (*outcome.value == 0) {
    Fail(root_request_.second, "E0835",
         where + ": static_assert failed: " + message, root_request_.first);
    return;
  }
}

}  // namespace Agni
