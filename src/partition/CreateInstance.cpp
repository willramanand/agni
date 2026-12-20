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
#include "ir/DataLayout.hpp"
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
#include "partition/InstanceQueries.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
size_t TypeDepth(const Type& t) {
  size_t depth = 1;
  if (t.m_Element) {
    depth = std::max(depth, 1 + TypeDepth(*t.m_Element));
  }
  if (t.m_Error) {
    depth = std::max(depth, 1 + TypeDepth(*t.m_Error));
  }
  if (t.m_Params) {
    for (const auto& p : *t.m_Params) {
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
  if (call.m_Generic->m_Builtin) {
    // SA.6 slice 3: the checker binds a builtin by its direct call only; no
    // body to clone.
    Fail(request.span_unit, "E9000",
         "internal compiler error: instance of @runtime::builtin fn '" +
             call.m_Generic->m_Name + "' requested; please report",
         request.span);
    return 0;
  }
  const auto link = InstanceLinkName(call.m_Generic->m_LinkName, call.m_Args);
  // A request includes cache hits. Attribute it to the template, even when
  // called by another module. Async construction can create a second instance
  // for poll.
  auto* counts =
      counters_.user && program_.m_Units[unit_of_.at(call.m_Generic)]->m_ShippedStd
          ? counters_.standard
          : counters_.user;
  if (counts) {
    ++counts->m_InstancesRequested;
  }
  if (const auto found = by_name_.find(link); found != by_name_.end()) {
    return found->second;
  }
  if (const Function* body = call.m_Generic->m_AsyncBody;
      body && !body->m_Generics.empty()) {
    // R9 s5: `await` on a generic async fn's operation instance names the
    // template's poll; the async fn's instance makes that poll beside itself.
    auto owner = std::make_shared<InstanceCall>();
    owner->m_Generic = body;
    owner->m_Args = call.m_Args;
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
  for (const auto& argument : call.m_Args) {
    if (expanding_.contains(call.m_Generic) || request.depth > limit ||
        TypeDepth(argument) > limit) {
      Fail(request.span_unit, "E0002",
           "generic instantiation of '" + call.m_Generic->m_Name +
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
  const size_t owner_unit = unit_of_.at(call.m_Generic);
  const size_t index = result_.instances.size();
  if (!memo_replay_) {
    by_name_.emplace(link, index);
    callees_.emplace_back();
    callee_units_.emplace_back();
    owners_.push_back(owner_unit);
    templates_.push_back(call.m_Generic);
    args_of_.push_back(call.m_Args);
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
  generic_ = call.m_Generic;
  arguments_ = &call.m_Args;
  current_ = index;
  request_span_ = request.span;
  request_unit_ = request.span_unit;
  root_request_ =
      request.root.value_or(std::pair{request.span, request.span_unit});
  current_depth_ = request.depth;
  current_unit_ = owner_unit;
  const auto& g = *call.m_Generic;
  auto f = std::make_unique<Function>();
  f->m_Name = g.m_Name;
  f->m_LinkName = link;
  f->m_InlineHint = g.m_InlineHint;
  f->m_BorrowFrom = g.m_BorrowFrom;
  f->m_BorrowSource = g.m_BorrowSource;
  f->m_BorrowFromFields = g.m_BorrowFromFields;
  f->m_BorrowFromMore = g.m_BorrowFromMore;
  f->m_BorrowSourcesMore = g.m_BorrowSourcesMore;
  f->m_BorrowField = g.m_BorrowField;
  f->m_BorrowCarried = g.m_BorrowCarried;
  f->m_StoreInto = g.m_StoreInto;
  f->m_StoreResult = g.m_StoreResult;
  f->m_ReceiverViewWritten = g.m_ReceiverViewWritten;
  f->m_ReceiverViewSpan = g.m_ReceiverViewSpan;
  f->m_ReceiverViewEntries = g.m_ReceiverViewEntries;
  f->m_ExportedReceiverView = g.m_ExportedReceiverView;
  f->m_InferredReceiverView = g.m_InferredReceiverView;
  f->m_Span = g.m_Span;
  f->m_Receiver = g.m_Receiver;
  f->m_UnsafeFunction = g.m_UnsafeFunction;
  f->m_UserAnnotations = g.m_UserAnnotations;
  f->m_TargetFeatures = g.m_TargetFeatures;  // H7.4
  f->m_CAbi =
      g.m_CAbi;  // H6.1: generic C fns are refused today; keep the convention
  f->m_Abi = g.m_Abi;
  f->m_NeverResult = g.m_NeverResult;
  // HX1.4 (L1437 / L1438): the borrow check reads these on the instance too
  // (recheck).
  f->m_FreshLoan = g.m_FreshLoan;
  f->m_CarriedView = g.m_CarriedView;
  f->m_LinearConsumer = g.m_LinearConsumer;
  f->m_ScopeBody = g.m_ScopeBody;
  f->m_Instance = true;
  // Fault injection (D466 test): the first instance keeps its generic result
  // type.
  f->m_Result =
      RecheckMode() == "fault" && index == 0 ? g.m_Result : Substitute(g.m_Result);
  if (Bailed()) {
    rollback_slot();
    return 0;
  }
  for (const auto& p : g.m_Parameters) {
    auto copy = p;
    copy.m_Type = Substitute(p.m_Type);
    if (Bailed()) {
      rollback_slot();
      return 0;
    }
    f->m_Parameters.push_back(std::move(copy));
  }
  // A <linear T> argument can make its owner a linear root only after
  // substitution. A by-value method in the defining module consumes that
  // root. The borrow checker still tracks obligations inside its fields.
  if (!f->m_LinearConsumer && g.m_Receiver && g.m_OwnerGenerics &&
      !f->m_Parameters.empty()) {
    const auto& self = f->m_Parameters.front().m_Type;
    if (self.m_Form == Type::Form::Named && self.m_Traits && self.m_Traits->m_LinearRoot) {
      const auto owner = program_.m_Structures->find(self.m_Name);
      if (owner != program_.m_Structures->end() && owner->second->m_InstanceOf) {
        const auto& decl = *owner->second->m_InstanceOf;
        f->m_LinearConsumer =
            !decl.m_Linear && !decl.m_RefStruct &&
            decl.m_ModuleName == program_.m_Units[current_unit_]->m_Module.m_Name;
      }
    }
  }
  if (f->m_ReceiverViewWritten) {
    if (!writable_program_) {
      RequestSerialBail("rcv");
      rollback_slot();
      return 0;
    }
    ResolveReceiverView(*program_.m_Units[current_unit_]->m_Source, program_, *f);
  }
  f->m_ReplacesParameters = g.m_ReplacesParameters;
  f->m_ReplacementSpans = g.m_ReplacementSpans;
  f->m_ReplacementCalls = g.m_ReplacementCalls;
  f->m_PartialMoves = g.m_PartialMoves;
  next_symbol_ = CachedMaxSymbol(g) + 1;
  active_partial_moves_ = &f->m_PartialMoves;
  instantiation_stack_.push_back(g.m_Name);
  struct StackPop {
    std::vector<std::string>& stack;
    ~StackPop() { stack.pop_back(); }
  } stack_pop{instantiation_stack_};
  f->m_Body = Clone(*g.m_Body);
  active_partial_moves_ = nullptr;
  if (Bailed()) {
    rollback_slot();
    return 0;
  }
  auto async_poll =
      g.m_AsyncFunction && g.m_AsyncOp && g.m_AsyncPoll
          ? MakeAsyncInstance(*f, *g.m_AsyncOp, *g.m_AsyncPoll, call.m_Args)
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
      by_name_.emplace(async_poll->m_LinkName, poll_index);
      callees_.push_back({index});
      callees_[index].push_back(poll_index);
      callee_units_.push_back(callee_units_[index]);
      owners_.push_back(owners_[index]);
      templates_.push_back(templates_[index]);
      args_of_.push_back(call.m_Args);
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
  callee_units_[current_].insert(unit_of_.at(call->m_Generic));
}

}  // namespace Agni
