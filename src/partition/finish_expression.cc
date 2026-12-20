#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/data_layout.h"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "partition/reachability.h"
#include "sema/associated_types.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/Span.hpp"

namespace Agni {

E Instantiator::FinishClone(const Expr& e, E c) {
  if (Bailed()) {
    return make_expr();
  }
  for (const auto& arm : e.arms) {
    c->arms.push_back(Clone(*arm));
    if (Bailed()) {
      return make_expr();
    }
  }
  c->count = e.count;
  c->type = Substitute(e.type);
  c->cast_type = Substitute(e.cast_type);
  if (e.kind == Expr::ArrayRepeat && e.count && !c->type.length_expr &&
      c->type.form == Type::Array && c->type.length != Type::unsized) {
    AstArenaPauseGuard pause;
    auto count_expr = make_expr();
    count_expr->kind = Expr::Integer;
    count_expr->span = e.count->span;
    count_expr->text = std::to_string(c->type.length);
    count_expr->type = Type{"usize"};
    count_expr->constant = Wide(c->type.length);
    c->count = to_shared_expr(std::move(count_expr));
  }
  // D1092: an ordinary generic T can conceal a frame or a holder that
  // needs its drop glue. Recheck both no-drop sinks after substitution.
  if (e.kind == Expr::PointerMethod && e.text == "forget" &&
      c->args.size() == 1 && c->args[0]->type.contains_released_linear()) {
    Fail(current_unit_, "E0102",
         "memory::forget cannot end a value whose cleanup may release a Linear "
         "value; let it drop",
         e.span);
    return c;
  }
  // The checker saw `T*`, not `void*`: an instance with T = void must not reach
  // the GEP.
  if (e.kind == Expr::PointerMethod && pointer_arithmetic_method(e.text) &&
      c->args[0]->type.pointer() && *c->args[0]->type.element == Type{"void"}) {
    Fail(current_unit_, "E0102",
         "pointer arithmetic needs a sized pointee; this generic instance "
         "makes '" +
             e.text + "' act on `" +
             (c->args[0]->type.form == Type::ConstPointer ? "const void*"
                                                          : "void*") +
             "`; cast to a sized type with cast<u8>() first",
         e.span);
    return c;
  }
  // D665: the checker saw `T`, not a borrow; T = &U (or a view) would copy a
  // loan out of raw memory with no lifetime.
  if (e.kind == Expr::PointerMethod && pointer_read_method(e.text) &&
      c->args[0]->type.pointer() && stores_borrow(*c->args[0]->type.element)) {
    Fail(current_unit_, "E0102",
         "'" + e.text + "' copies `" +
             display_diagnostic_type(program_, *c->args[0]->type.element) +
             "` out of raw memory with no lifetime; this generic instance "
             "reads a "
             "pointee holding a borrow",
         e.span);
    return c;
  }
  // RF1.d (D1027): a generic-side transmute / bitcast, sized now that T is
  // concrete.
  if (e.kind == Expr::PointerMethod &&
      (e.text == "transmute" || e.text == "bitcast") && c->args.size() == 1 &&
      (TypeMentionsAnyParameter(e.args[0]->type) ||
       TypeMentionsAnyParameter(e.type))) {
    if (const auto why = byte_cast_instance_error(program_, e.text,
                                                  c->args[0]->type, c->type);
        !why.empty()) {
      Fail(current_unit_,
           e.text == "bitcast" && why.find("Plain") != std::string::npos
               ? "E0832"
               : "E0831",
           why, e.span);
      return c;
    }
  }
  // D667: `*p` (or `(*p)[i]`, `(*p).f`) read as a value with T = a borrow
  // copies a loan out of raw memory, like `p.read()` above.
  if (e.raw_value_read && stores_borrow(c->type)) {
    Fail(current_unit_, "E0102",
         "`*p` copies `" + display_diagnostic_type(program_, c->type) +
             "` out of raw memory with no lifetime; this generic instance "
             "reads a "
             "pointee holding a borrow by value",
         e.span);
    return c;
  }
  c->raw_value_read = e.raw_value_read;
  c->range_index = e.range_index;
  c->autoref = e.autoref;
  c->constant = e.constant;
  c->floating_constant = e.floating_constant;
  c->symbol = e.kind == Expr::Temporary ? DeclareRemappedSymbol(e.symbol)
              : e.kind == Expr::Name    ? RemapSymbol(e.symbol)
                                        : e.symbol;
  c->parenthesized = e.parenthesized;
  c->literal = e.literal;
  c->tree_depth = e.tree_depth;
  c->module_segments = e.module_segments;
  c->type_args = e.type_args;
  c->type_args_on_type = e.type_args_on_type;
  c->link_name = e.link_name;
  c->bound_interface = e.bound_interface;
  c->dyn_interface = e.dyn_interface;
  c->dyn_slot = e.dyn_slot;
  c->bound_arguments = e.bound_arguments;
  c->borrow_source = e.borrow_source;
  c->borrow_field = e.borrow_field;
  c->borrow_carried = e.borrow_carried;
  c->borrow_sources_more = e.borrow_sources_more;
  // Store plans use argument indices, which substitution preserves.
  c->store_into = e.store_into;
  c->store_result = e.store_result;
  c->moves_opaque_inputs = e.moves_opaque_inputs;
  c->is_place = e.is_place;
  c->mutable_place = e.mutable_place;
  c->terminates = e.terminates;
  c->statement_match = e.statement_match;
  c->operands_first = e.operands_first;
  c->fresh_loan = e.fresh_loan;
  c->carried_view = e.carried_view;
  c->scoped_spawn = e.scoped_spawn;
  c->params_pack = e.params_pack;
  c->inferred_capture = e.inferred_capture;
  c->rest_defaults = e.rest_defaults;
  c->redundant_cast = e.redundant_cast;
  c->union_member = e.union_member;
  c->prechecked = e.prechecked;
  c->interpolation = e.interpolation;
  c->result_constructor = e.result_constructor;
  c->wrap = e.wrap;
  c->layout_query = e.layout_query;
  c->field_names = e.field_names;
  c->field_indices = e.field_indices;
  c->dyn_slot_calls = e.dyn_slot_calls;
  if (e.kind == Expr::Cast && e.dyn_interface) {
    DynVtable(*c);
  }
  if (e.kind == Expr::Name && e.bound_interface) {
    AssociatedConstant(*c);
  }
  if (e.kind == Expr::Name && e.symbol == -1 &&
      e.dyn_slot != Expr::fn_pointer_slot && !e.bound_interface &&
      e.link_name.Empty() && generic_ && arguments_) {
    for (size_t i = 0; i < generic_->generics.size() && i < arguments_->size();
         ++i) {
      const auto& gp = generic_->generics[i];
      if (gp.const_type && gp.name == e.text &&
          IsConstArgument((*arguments_)[i])) {
        const Wide value = const_argument_value((*arguments_)[i]);
        c->constant = value;
        c->literal = Expr::Literal::Number;
        if (value >= 0) {
          c->kind = Expr::Integer;
          c->text = const_argument_text(value);
        } else {
          c->kind = Expr::Unary;
          c->text = "-";
          auto pos = make_expr();
          pos->kind = Expr::Integer;
          pos->span = e.span;
          pos->text = const_argument_text(-value);
          pos->type = c->type;
          pos->literal = Expr::Literal::Number;
          c->args.clear();
          c->args.push_back(std::move(pos));
        }
        break;
      }
    }
  }
  // d4 slice 4 (D756): `own Fn(..)` of a generic fn's closure fills its vtable
  // here too.
  if (e.kind == Expr::Cast && e.link_name.Empty() &&
      (c->type.interface_reference() || c->type.owned_closure()) &&
      c->type.element->fn_interface()) {
    return FnVtable(std::move(c));
  }
  if (e.link_name == closure_bound_call) {
    ClosureCall(*c, e.span);
    return c;
  }
  // SO.2 slice 2 (D-B8): a `&T` / `&mut T` argument meets a bound whose
  // requirements read only through `self: &Self` (checker
  // reads_through_shared_self); its bound calls get
  // `&P` = `& &T`, so the receiver is read once to reach the `&T` the method
  // takes.
  if (e.link_name.StartsWith("crux_bound$") && !c->args.empty() &&
      c->args[0]->type.reference() && c->args[0]->type.element &&
      c->args[0]->type.element->reference() &&
      c->args[0]->type.element->element &&
      c->args[0]->type.element->element->form == Type::Named) {
    auto dereference = make_expr();
    dereference->kind = Expr::Dereference;
    dereference->span = c->args[0]->span;
    dereference->type = *c->args[0]->type.element;
    dereference->is_place = true;
    dereference->args.push_back(std::move(c->args[0]));
    // Reading through &&mut T cannot copy the unique reference. Reborrow its
    // pointee as &T, the receiver required by this shared-only bound.
    if (dereference->type.form == Type::MutableReference) {
      auto pointee = make_expr();
      pointee->kind = Expr::Dereference;
      pointee->span = dereference->span;
      pointee->type = *dereference->type.element;
      pointee->is_place = true;
      // Fold *(&place) before borrowing so the loan follows the original place.
      auto& receiver = dereference->args[0];
      if (receiver->kind == Expr::Borrow) {
        pointee->args.push_back(OperandValue(std::move(receiver)));
      } else {
        pointee->args.push_back(std::move(dereference));
      }
      auto shared = make_expr();
      shared->kind = Expr::Borrow;
      shared->span = pointee->span;
      shared->text = "&";
      shared->type = Type::compose(Type::SharedReference, pointee->type);
      shared->args.push_back(std::move(pointee));
      c->args[0] = std::move(shared);
    } else {
      c->args[0] = std::move(dereference);
    }
  }
  if (e.instance_call) {
    auto call = std::make_shared<InstanceCall>();
    call->generic = e.instance_call->generic;
    for (const auto& argument : e.instance_call->args) {
      call->args.push_back(Substitute(argument));
    }
    if (!in_unsafe_block_ && e.kind == Expr::Call && c->args.size() > 1 &&
        !call->generic->parameters.empty() &&
        call->generic->parameters[0].name == "self") {
      const Type* base = &c->args[0]->type;
      while (base->reference() || base->form == Type::Owner) {
        base = base->element.get();
      }
      if (base->traits && base->traits->never_drops &&
          std::any_of(c->args.begin() + 1, c->args.end(), [](const E& arg) {
            return arg->type.contains_released_linear();
          })) {
        if (!writable_program_) {
          RequestSerialBail("unsafe");
          return c;
        }
        RecordFailure(*program_.units[current_unit_]->source,
                      diagnostic_rules::make_unsafe_diagnostic(
                          *program_.units[current_unit_]->source,
                          "storing a value whose cleanup may "
                          "release a Linear value in Uninit "
                          "requires an `unsafe { }` block",
                          e.span));
        RequestSerialBail("fail");
        return c;
      }
    }
    // L-7 slice 2: a table loader called from a generic body checks its table
    // type here, once the instance makes it concrete (the checker skipped a
    // parameter).
    if (call->generic->foreign_table && !call->args.empty() &&
        !TypeMentionsAnyParameter(call->args[0])) {
      std::string why;
      if (!symbol_table_shape(program_, call->args[0], why)) {
        Fail(current_unit_, "E0872", why + " ('" + call->generic->name + "')",
             e.span);
        return c;
      }
    }
    c->link_name = instance_link_name(call->generic->link_name, call->args);
    c->instance_call = call;
    QueueCallee(call, e.span);
  } else if (e.link_name.StartsWith("crux_bound$") && e.kind == Expr::Call &&
             e.cast_type->form == Type::Parameter) {
    // R4-1 (D946): `T.name(..)` names its Self type (cast_type) instead of a
    // receiver: the instance's T picks the concrete fn, a direct call (no
    // table).
    Expr probe;
    probe.span = e.span;
    probe.text = e.text.substr(e.text.rfind('.') + 1);
    probe.bound_interface = e.bound_interface;
    probe.bound_arguments = e.bound_arguments;
    if (auto call = TemplateMethod(probe, c->cast_type)) {
      c->link_name = instance_link_name(call->generic->link_name, call->args);
      c->instance_call = call;
      QueueCallee(call, e.span);
    } else {
      c->link_name = ConcreteMethod(probe, c->cast_type);
      NoteCallee(c->link_name);
    }
  } else if (auto call =
                 e.link_name.StartsWith("crux_bound$") && !c->args.empty()
                     ? TemplateMethod(e, c->args[0]->type)
                     : nullptr) {
    // D479: a bound call on a generic struct / enum instance -> its template's
    // method (generic over the template params), instantiated with the
    // instance's args.
    c->link_name = instance_link_name(call->generic->link_name, call->args);
    c->instance_call = call;
    QueueCallee(call, e.span);
  } else if (e.link_name.StartsWith("crux_bound$") && !c->args.empty()) {
    c->link_name = ConcreteMethod(e, c->args[0]->type);
    NoteCallee(c->link_name);
  } else if (e.kind == Expr::Await && e.link_name.Empty() && !e.instance_call &&
             !c->args.empty()) {
    const Type& op_type = c->args[0]->type;
    if (const Structure* s = op_type.form == Type::Named
                                 ? FindStructure(op_type.name)
                                 : nullptr) {
      if (s->instance_of && s->instance_of->async_fn &&
          s->instance_of->async_fn->async_poll) {
        auto poll_call = std::make_shared<InstanceCall>();
        poll_call->generic = s->instance_of->async_fn->async_poll;
        poll_call->args = s->instance_args;
        c->link_name =
            instance_link_name(poll_call->generic->link_name, poll_call->args);
        c->instance_call = poll_call;
        QueueCallee(poll_call, e.span);
      } else if (s->async_fn && s->async_fn->async_poll) {
        c->link_name = s->async_fn->async_poll->link_name;
        NoteCallee(c->link_name);
      } else if (const auto* op_iface =
                     program_.lang_interface(LangItem::Operation)) {
        Expr probe;
        probe.span = e.span;
        probe.text = "poll";
        probe.bound_interface = op_iface;
        if (auto op_call = TemplateMethod(probe, op_type)) {
          c->link_name =
              instance_link_name(op_call->generic->link_name, op_call->args);
          c->instance_call = op_call;
          QueueCallee(op_call, e.span);
        } else {
          c->link_name = ConcreteMethod(probe, op_type);
          NoteCallee(c->link_name);
        }
      }
    }
  } else if (e.kind == Expr::Call || e.kind == Expr::MethodCall) {
    NoteCallee(e.link_name);
  }
  return c;
}

}  // namespace Agni
