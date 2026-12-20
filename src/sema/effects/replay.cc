#include "sema/effects/replay.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/ast.h"
#include "model/body_effects.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/substitution.h"
#include "sema/types/construction.h"
#include "source/span.h"

namespace crux {

namespace {
bool ArgsMatchGenerics(const std::vector<GenericParam>& generics,
                       const std::vector<Type>& args) {
  if (generics.size() != args.size()) {
    return false;
  }
  for (size_t i = 0; i < args.size(); ++i) {
    if (const_argument(args[i]) != static_cast<bool>(generics[i].const_type)) {
      return false;
    }
  }
  return true;
}

}  // namespace

EffectReplay::EffectReplay(Program& program, std::vector<Calls>& unit_calls,
                           CallsByFunction& function_calls)
    : program_(program),
      unit_calls_(unit_calls),
      function_calls_(function_calls) {
  for (size_t ui = 0; ui < program_.units.size(); ++ui) {
    const auto& u = program_.units[ui];
    for (auto& fn : u->module.functions) {
      if (!fn.link_name.empty()) {
        fns_.emplace(fn.link_name, std::pair{&fn, ui});
      }
    }
    for (auto& fp : u->module.synthesized_methods) {
      if (fp && !fp->link_name.empty()) {
        fns_.emplace(fp->link_name, std::pair{fp.get(), ui});
      }
    }
    for (const auto& iface : u->module.interfaces) {
      ifaces_.emplace(iface.module_name + '.' + iface.name, &iface);
    }
  }
}

std::pair<Function*, size_t> EffectReplay::FindFn(
    const std::string& link_name) {
  while (indexed_async_polls_ < program_.async_polls.size()) {
    const auto& poll = program_.async_polls[indexed_async_polls_++];
    if (poll && !poll->link_name.empty()) {
      fns_.emplace(poll->link_name, std::pair{poll.get(), SIZE_MAX});
    }
  }
  const auto found = fns_.find(link_name);
  return found != fns_.end() ? found->second
                             : std::pair<Function*, size_t>{nullptr, SIZE_MAX};
}

void EffectReplay::PushReplayedCall(size_t unit_idx, const Function* caller,
                                    const Function* callee,
                                    const std::vector<Type>& args) {
  if (!callee || callee->builtin) {
    return;
  }
  auto call = std::make_shared<InstanceCall>();
  call->generic = callee;
  call->args = args;
  if (caller) {
    function_calls_[caller].push_back(std::move(call));
  } else if (unit_idx < unit_calls_.size()) {
    unit_calls_[unit_idx].push_back(std::move(call));
  }
}

ReplayAction EffectReplay::Apply(const RecordedEffect& fx, size_t unit_idx) {
  if (unit_idx >= program_.units.size()) {
    return false;
  }
  Unit* const use_unit = program_.units[unit_idx].get();

  switch (fx.kind) {
    case SummaryEffect::kTypeInstance: {
      if ((fx.primary != "S" && fx.primary != "E") || fx.member.empty()) {
        return false;
      }
      auto args = DecodeAllArgs(fx.args);
      if (!args) {
        return false;
      }
      if (fx.primary == "S") {
        if (!program_.structures) {
          return false;
        }
        const auto s = program_.structures->find(fx.member);
        if (s == program_.structures->end() || s->second->poisoned ||
            !ArgsMatchGenerics(s->second->generics, *args)) {
          return false;
        }
        InstantiateType(program_, s->second, nullptr, std::move(*args),
                        use_unit, s->second->span);
        return true;
      }
      if (!program_.enumerations) {
        return false;
      }
      const auto e = program_.enumerations->find(fx.member);
      if (e == program_.enumerations->end() || e->second->poisoned ||
          !ArgsMatchGenerics(e->second->generics, *args)) {
        return false;
      }
      InstantiateType(program_, nullptr, e->second, std::move(*args), use_unit,
                      e->second->span);
      return true;
    }
    case SummaryEffect::kTuple: {
      if (!fx.primary.empty() || !fx.member.empty() || fx.args.size() < 2) {
        return false;
      }
      auto elems = DecodeAllArgs(fx.args);
      if (!elems) {
        return false;
      }
      MakeTuple(program_, use_unit, std::move(*elems), Span{});
      return true;
    }
    case SummaryEffect::kResultShape: {
      if (!fx.primary.empty() || !fx.member.empty() || fx.args.size() != 2) {
        return false;
      }
      auto args = DecodeAllArgs(fx.args);
      if (!args) {
        return false;
      }
      const Type res =
          Type::result(std::move((*args)[0]), std::move((*args)[1]));
      ResolveResultShape(program_, *use_unit, res, Span{});
      return true;
    }
    case SummaryEffect::kDynamicCall: {
      if (fx.primary.empty() || fx.member.empty() || fx.args.size() != 1 ||
          !ifaces_.contains(fx.primary)) {
        return false;
      }
      auto args = DecodeAllArgs(fx.args);
      if (!args) {
        return false;
      }
      const Type& concrete = (*args)[0];
      const std::vector<Type>* inst_args = nullptr;
      if (program_.structures) {
        if (const auto s = program_.structures->find(concrete.name);
            s != program_.structures->end() && s->second->instance_of) {
          inst_args = &s->second->instance_args;
        }
      }
      if (!inst_args && program_.enumerations) {
        if (const auto e = program_.enumerations->find(concrete.name);
            e != program_.enumerations->end() && e->second->instance_of) {
          inst_args = &e->second->instance_args;
        }
      }
      if (!inst_args) {
        return false;
      }
      std::string_view slot_cur = fx.member;
      const auto caller_name = TakeLenPrefixed(slot_cur);
      if (!caller_name || caller_name->empty() || slot_cur.empty()) {
        return false;
      }
      const Function* caller = FindFn(std::string(*caller_name)).first;
      if (!caller) {
        return false;
      }
      while (!slot_cur.empty()) {
        const auto slot_name = TakeLenPrefixed(slot_cur);
        if (!slot_name || slot_name->empty()) {
          return false;
        }
        const auto [method, owner_idx] = FindFn(std::string(*slot_name));
        (void)owner_idx;
        if (!method || method->generics.size() != inst_args->size()) {
          return false;
        }
        PushReplayedCall(unit_idx, caller, method, *inst_args);
      }
      return true;
    }
    case SummaryEffect::kGenericCall: {
      if (fx.primary.empty() || fx.member.empty()) {
        return false;
      }
      const Function* caller = FindFn(fx.member).first;
      const auto [callee, owner_idx] = FindFn(fx.primary);
      if (!caller || !callee || owner_idx >= program_.units.size() ||
          callee->generics.size() != fx.args.size()) {
        return false;
      }
      auto args = DecodeAllArgs(fx.args);
      if (!args || !ArgsMatchGenerics(callee->generics, *args)) {
        return false;
      }
      PushReplayedCall(unit_idx, caller, callee, *args);
      if (!callee->builtin) {
        return ReplayGenericCall{callee, std::move(*args), use_unit};
      }
      return true;
    }
    case SummaryEffect::kAsyncOperation: {
      if (fx.primary.empty() || !fx.member.empty() || !fx.args.empty()) {
        return false;
      }
      const auto [target, owner_idx] = FindFn(fx.primary);
      if (!target || !target->async_function) {
        return false;
      }
      return ReplayAsyncOperation{owner_idx, target};
    }
    case SummaryEffect::kAsyncPoll:
    case SummaryEffect::kOperationPoll:
    case SummaryEffect::kWriteInstance: {
      if (fx.primary.empty() || fx.member.empty()) {
        return false;
      }
      const Function* caller = FindFn(fx.member).first;
      const auto [target, owner_idx] = FindFn(fx.primary);
      (void)owner_idx;
      if (!caller || !target || target->generics.size() != fx.args.size()) {
        return false;
      }
      auto args = DecodeAllArgs(fx.args);
      if (!args || !ArgsMatchGenerics(target->generics, *args)) {
        return false;
      }
      PushReplayedCall(unit_idx, caller, target, *args);
      return true;
    }
    case SummaryEffect::kClosure:
    case SummaryEffect::kDiagnostic:
    case SummaryEffect::kRegistry:
    case SummaryEffect::kBorrowDiagnostic:
    case SummaryEffect::kCount:
      return false;
  }
  return false;
}

}  // namespace crux
