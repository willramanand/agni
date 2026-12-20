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
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/Span.hpp"

namespace Agni {

void Instantiator::ClosureCall(Expr& c, Span span) {
  // d4 slice 2 (D752): an FnOnce-bounded call passes `move f` (args[0] typed F
  // itself).
  const bool by_value = c.args[0]->kind == Expr::Move;
  const Type target = by_value ? c.args[0]->type : *c.args[0]->type.element;
  // d3 slice 5 (D750): F = `&Fn(A): R` / `&mut FnMut(A): R` -> a vtable slot 0
  // call on the fat reference (as the checker shapes a direct `&Fn` call).
  const bool fn_reference =
      target.interface_reference() && target.element->fn_interface();
  if (target.fn_pointer() || fn_reference) {
    // By value (`&f` / `move f` here) -> `f`; d3 slice 3 `f: &F` -> `*f`.
    if (c.args[0]->kind == Expr::Borrow || by_value) {
      auto callee = std::move(c.args[0]->args[0]);
      c.args[0] = std::move(callee);
    } else {
      auto deref = make_expr();
      deref->kind = Expr::Dereference;
      deref->span = c.args[0]->span;
      deref->type = target;
      deref->is_place = true;
      deref->args.push_back(std::move(c.args[0]));
      c.args[0] = std::move(deref);
    }
    c.link_name.Clear();
    c.dyn_slot = fn_reference ? 0 : Expr::fn_pointer_slot;
    c.dyn_interface = nullptr;
    return;
  }
  const Structure* found =
      target.form == Type::Named ? FindStructureSv(target.name.str()) : nullptr;
  if (!found || !found->closure) {
    Fail(current_unit_, "E0102",
         "internal: a closure-bound call in a generic instance got " +
             display_diagnostic_type(program_, target),
         span);
    return;
  }
  const Function& closure = *found->closure;
  // `move f` on an Fn / FnMut closure type: its fn takes the env by reference,
  // so the call borrows `f` (dropped at its scope end as usual); an FnOnce env
  // stays by value.
  if (by_value && !found->closure_once) {
    c.args[0]->kind = Expr::Borrow;
    c.args[0]->text = found->closure_mutable ? "&mut" : "&";
    c.args[0]->type = found->closure_mutable
                          ? Type::compose(Type::MutableReference, target)
                          : Type::compose(Type::SharedReference, target);
    // The FnOnce bound gave up `f` (owned here, its last use), so an FnMut
    // env's
    // `&mut f` is fine on an immutable binding (`f: F`): the D115 recheck
    // borrows it.
    if (found->closure_mutable) {
      for (Expr* place = c.args[0]->args[0].get(); place;
           place = place->kind == Expr::Member ? place->args[0].get()
                                               : nullptr) {
        place->mutable_place = true;
      }
    }
  }
  c.text = closure.name;
  c.link_name = ClosureLink(*found, span, &c);
  c.dyn_slot = -1;
}

std::string Instantiator::ClosureLink(const Structure& env, Span span,
                                      Expr* call_site) {
  const Function& closure = *env.closure;
  if (closure.generics.empty() || !env.instance_of) {
    NoteCallee(closure.link_name);
    return closure.link_name;
  }
  auto call = std::make_shared<InstanceCall>();
  call->generic = &closure;
  call->args = env.instance_args;
  auto link = instance_link_name(closure.link_name, call->args);
  if (call_site) {
    call_site->instance_call = call;
  }
  QueueCallee(call, span);
  return link;
}

E Instantiator::FnVtable(E c) {
  const Type concrete = *c->args[0]->type.element;
  const Type& sig = *c->type.element;
  if (concrete.owned_closure()) {
    // A borrow of an erased owner loads the existing vtable at runtime.
    return c;
  }
  if (concrete.fn_pointer()) {
    c->link_name = std::string(fn_pointer_vtable);
    return c;
  }
  if (concrete.interface_reference()) {
    if (concrete != c->type) {
      Fail(current_unit_, "E0901",
           "a `" + display_diagnostic_type(program_, concrete) +
               "` through a bounded `&F` as `" +
               display_diagnostic_type(program_, c->type) +
               "` is not implemented yet; pass it as `f: F`",
           c->span);
      return c;
    }
    auto deref = make_expr();
    deref->kind = Expr::Dereference;
    deref->span = c->span;
    deref->type = concrete;
    deref->is_place = true;
    deref->args.push_back(std::move(c->args[0]));
    return deref;
  }
  const Structure* found = concrete.form == Type::Named
                               ? FindStructureSv(concrete.name.str())
                               : nullptr;
  if (!found || !found->closure) {
    Fail(current_unit_, "E0102",
         "internal: a bounded `&F` as `&Fn` in a generic instance got " +
             display_diagnostic_type(program_, concrete),
         c->span);
    return c;
  }
  c->link_name = "crux_vt$" + concrete.name.str() + '$' +
                 sig.name.str().substr(0, sig.name.str().find('('));
  c->field_names = {ClosureLink(*found, c->span)};
  return c;
}

E Instantiator::CloneNode(const Expr& e) {
  auto c = make_expr();
  c->kind = e.kind;
  c->span = e.span;
  c->text = e.text;
  return c;
}

}  // namespace Agni
