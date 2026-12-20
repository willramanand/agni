#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/DepthLimits.hpp"
#include "base/OriginWork.hpp"
#include "ir/data_layout.h"
#include "model/Ast.hpp"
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
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/instance_queries.h"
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
size_t TypeDepth(const Type& t) {
  size_t depth = 1;
  if (t.element) {
    depth = std::max(depth, 1 + TypeDepth(*t.element));
  }
  if (t.error) {
    depth = std::max(depth, 1 + TypeDepth(*t.error));
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      depth = std::max(depth, 1 + TypeDepth(p));
    }
  }
  return depth;
}
}  // namespace
size_t Instantiator::Create(const InstantiationRequest& request) {
  if (Bailed()) {
    return 0;
  }
  const auto& call = *request.call;
  if (call.generic->builtin) {
    // SA.6 slice 3: the checker binds a builtin by its direct call only; no
    // body to clone.
    Fail(request.span_unit, "E9000",
         "internal compiler error: instance of @runtime::builtin fn '" +
             call.generic->name + "' requested; please report",
         request.span);
    return 0;
  }
  const auto link = instance_link_name(call.generic->link_name, call.args);
  // A request includes cache hits. Attribute it to the template, even when
  // called by another module. Async construction can create a second instance
  // for poll.
  auto* counts =
      counters_.user && program_.units[unit_of_.at(call.generic)]->shipped_std
          ? counters_.standard
          : counters_.user;
  if (counts) {
    ++counts->m_InstancesRequested;
  }
  if (const auto found = by_name_.find(link); found != by_name_.end()) {
    return found->second;
  }
  if (const Function* body = call.generic->async_body;
      body && !body->generics.empty()) {
    // R9 s5: `await` on a generic async fn's operation instance names the
    // template's poll; the async fn's instance makes that poll beside itself.
    auto owner = std::make_shared<InstanceCall>();
    owner->generic = body;
    owner->args = call.args;
    Create({owner, request.span, request.span_unit, request.depth});
    if (Bailed()) {
      return 0;
    }
    return by_name_.at(link);
  }
  // D117: bounded by the representation limits only; polymorphic recursion
  // (`f<&T>` from `f<T>`) grows the argument types until the type nesting limit
  // stops it: E0002.
  const size_t limit = GetDepthLimits().m_Type;
  for (const auto& argument : call.args) {
    if (expanding_.contains(call.generic) || request.depth > limit ||
        TypeDepth(argument) > limit) {
      Fail(request.span_unit, "E0002",
           "generic instantiation of '" + call.generic->name +
               "' nests too deeply (polymorphic recursion?): type nesting "
               "exceeds the "
               "compiler's stack-derived limit of " +
               std::to_string(limit) + " levels",
           request.span);
      return 0;
    }
  }
  // c4 slice 2 (D465): arguments with cleanup need no instance-side facts:
  // lowering drops and moves by the substituted types (runtime live / moved
  // flags), and the generic body's borrow check already treated each unbounded
  // parameter as a move-only value.
  const size_t owner_unit = unit_of_.at(call.generic);
  const size_t index = result_.instances.size();
  if (!memo_replay_) {
    by_name_.emplace(link, index);
    callees_.emplace_back();
    callee_units_.emplace_back();
    owners_.push_back(owner_unit);
    templates_.push_back(call.generic);
    args_of_.push_back(call.args);
  }
  auto rollback_slot = [&] {
    if (!memo_replay_) {
      by_name_.erase(link);
      if (index + 1 == owners_.size()) {
        callees_.pop_back();
        callee_units_.pop_back();
        owners_.pop_back();
        templates_.pop_back();
        args_of_.pop_back();
      }
    }
  };
  generic_ = call.generic;
  arguments_ = &call.args;
  current_ = index;
  request_span_ = request.span;
  request_unit_ = request.span_unit;
  root_request_ =
      request.root.value_or(std::pair{request.span, request.span_unit});
  current_depth_ = request.depth;
  current_unit_ = owner_unit;
  const auto& g = *call.generic;
  auto f = std::make_unique<Function>();
  f->name = g.name;
  f->link_name = link;
  f->inline_hint = g.inline_hint;
  f->borrow_from = g.borrow_from;
  f->borrow_source = g.borrow_source;
  f->borrow_from_fields = g.borrow_from_fields;
  f->borrow_from_more = g.borrow_from_more;
  f->borrow_sources_more = g.borrow_sources_more;
  f->borrow_field = g.borrow_field;
  f->borrow_carried = g.borrow_carried;
  f->store_into = g.store_into;
  f->store_result = g.store_result;
  f->receiver_view_written = g.receiver_view_written;
  f->receiver_view_span = g.receiver_view_span;
  f->receiver_view_entries = g.receiver_view_entries;
  f->exported_receiver_view = g.exported_receiver_view;
  f->inferred_receiver_view = g.inferred_receiver_view;
  f->span = g.span;
  f->receiver = g.receiver;
  f->unsafe_function = g.unsafe_function;
  f->user_annotations = g.user_annotations;
  f->target_features = g.target_features;  // H7.4
  f->c_abi =
      g.c_abi;  // H6.1: generic C fns are refused today; keep the convention
  f->abi = g.abi;
  f->never_result = g.never_result;
  // HX1.4 (L1437 / L1438): the borrow check reads these on the instance too
  // (recheck).
  f->fresh_loan = g.fresh_loan;
  f->carried_view = g.carried_view;
  f->linear_consumer = g.linear_consumer;
  f->scope_body = g.scope_body;
  f->instance = true;
  // Fault injection (D466 test): the first instance keeps its generic result
  // type.
  f->result =
      RecheckMode() == "fault" && index == 0 ? g.result : Substitute(g.result);
  if (Bailed()) {
    rollback_slot();
    return 0;
  }
  for (const auto& p : g.parameters) {
    auto copy = p;
    copy.type = Substitute(p.type);
    if (Bailed()) {
      rollback_slot();
      return 0;
    }
    f->parameters.push_back(std::move(copy));
  }
  // A <linear T> argument can make its owner a linear root only after
  // substitution. A by-value method in the defining module consumes that
  // root. The borrow checker still tracks obligations inside its fields.
  if (!f->linear_consumer && g.receiver && g.owner_generics &&
      !f->parameters.empty()) {
    const auto& self = f->parameters.front().type;
    if (self.form == Type::Named && self.traits && self.traits->linear_root) {
      const auto owner = program_.structures->find(self.name);
      if (owner != program_.structures->end() && owner->second->instance_of) {
        const auto& decl = *owner->second->instance_of;
        f->linear_consumer =
            !decl.linear && !decl.ref_struct &&
            decl.module_name == program_.units[current_unit_]->module.name;
      }
    }
  }
  if (f->receiver_view_written) {
    if (!writable_program_) {
      RequestSerialBail("rcv");
      rollback_slot();
      return 0;
    }
    resolve_receiver_view(*program_.units[current_unit_]->source, program_, *f);
  }
  f->replaces_parameters = g.replaces_parameters;
  f->replacement_spans = g.replacement_spans;
  f->replacement_calls = g.replacement_calls;
  f->partial_moves = g.partial_moves;
  next_symbol_ = CachedMaxSymbol(g) + 1;
  active_partial_moves_ = &f->partial_moves;
  instantiation_stack_.push_back(g.name);
  struct StackPop {
    std::vector<std::string>& stack;
    ~StackPop() { stack.pop_back(); }
  } stack_pop{instantiation_stack_};
  f->body = Clone(*g.body);
  active_partial_moves_ = nullptr;
  if (Bailed()) {
    rollback_slot();
    return 0;
  }
  auto async_poll =
      g.async_function && g.async_op && g.async_poll
          ? MakeAsyncInstance(*f, *g.async_op, *g.async_poll, call.args)
          : nullptr;
  result_.instances.push_back(std::move(f));
  result_.instance_units.push_back(current_unit_);
  if (counts) {
    ++counts->m_InstancesCreated;
  }
  if (async_poll) {
    // The poll is an instance of its own (lowering emits `<f>$op<A..>.poll`
    // from the instance body); placing either places both.
    if (!memo_replay_) {
      const size_t poll_index = result_.instances.size();
      by_name_.emplace(async_poll->link_name, poll_index);
      callees_.push_back({index});
      callees_[index].push_back(poll_index);
      callee_units_.push_back(callee_units_[index]);
      owners_.push_back(owners_[index]);
      templates_.push_back(templates_[index]);
      args_of_.push_back(call.args);
    }
    result_.instances.push_back(std::move(async_poll));
    result_.instance_units.push_back(current_unit_);
    if (counts) {
      ++counts->m_InstancesCreated;
    }
  }
  return index;
}

void Instantiator::NoteCallee(const std::string& link) {
  if (expanding_concrete_ || memo_replay_) {
    return;
  }
  if (const auto found = unit_of_link_.find(link);
      found != unit_of_link_.end()) {
    callee_units_[current_].insert(found->second);
  }
}

void Instantiator::QueueCallee(const std::shared_ptr<const InstanceCall>& call,
                               Span span) {
  if (expanding_concrete_ || memo_replay_) {
    return;
  }
  pending_.emplace_back(
      current_, InstantiationRequest{call, span, current_unit_,
                                     current_depth_ + 1, root_request_});
  callee_units_[current_].insert(unit_of_.at(call->generic));
}

}  // namespace Agni
