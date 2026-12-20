#include "sema/effects/Replay.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/types/Construction.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
bool ArgsMatchGenerics(const std::vector<GenericParam>& generics,
                       const std::vector<Type>& args) {
  if (generics.size() != args.size()) {
    return false;
  }
  for (size_t i = 0; i < args.size(); ++i) {
    if (IsConstArgument(args[i]) != static_cast<bool>(generics[i].m_ConstType)) {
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
  for (size_t ui = 0; ui < program_.m_Units.size(); ++ui) {
    const auto& u = program_.m_Units[ui];
    for (auto& fn : u->m_Module.m_Functions) {
      if (!fn.m_LinkName.empty()) {
        fns_.emplace(fn.m_LinkName, std::pair{&fn, ui});
      }
    }
    for (auto& fp : u->m_Module.m_SynthesizedMethods) {
      if (fp && !fp->m_LinkName.empty()) {
        fns_.emplace(fp->m_LinkName, std::pair{fp.get(), ui});
      }
    }
    for (const auto& iface : u->m_Module.m_Interfaces) {
      ifaces_.emplace(iface.m_ModuleName + '.' + iface.m_Name, &iface);
    }
  }
}

std::pair<Function*, size_t> EffectReplay::FindFn(
    const std::string& link_name) {
  while (indexed_async_polls_ < program_.m_AsyncPolls.size()) {
    const auto& poll = program_.m_AsyncPolls[indexed_async_polls_++];
    if (poll && !poll->m_LinkName.empty()) {
      fns_.emplace(poll->m_LinkName, std::pair{poll.get(), SIZE_MAX});
    }
  }
  const auto found = fns_.find(link_name);
  return found != fns_.end() ? found->second
                             : std::pair<Function*, size_t>{nullptr, SIZE_MAX};
}

void EffectReplay::PushReplayedCall(size_t unit_idx, const Function* caller,
                                    const Function* callee,
                                    const std::vector<Type>& args) {
  if (!callee || callee->m_Builtin) {
    return;
  }
  auto call = std::make_shared<InstanceCall>();
  call->m_Generic = callee;
  call->m_Args = args;
  if (caller) {
    function_calls_[caller].push_back(std::move(call));
  } else if (unit_idx < unit_calls_.size()) {
    unit_calls_[unit_idx].push_back(std::move(call));
  }
}

ReplayAction EffectReplay::Apply(const RecordedEffect& fx, size_t unit_idx) {
  if (unit_idx >= program_.m_Units.size()) {
    return false;
  }
  Unit* const use_unit = program_.m_Units[unit_idx].get();

  switch (fx.m_Kind) {
    case SummaryEffect::TypeInstance: {
      if ((fx.m_Primary != "S" && fx.m_Primary != "E") || fx.m_Member.empty()) {
        return false;
      }
      auto args = DecodeAllArgs(fx.m_Args);
      if (!args) {
        return false;
      }
      if (fx.m_Primary == "S") {
        if (!program_.m_Structures) {
          return false;
        }
        const auto s = program_.m_Structures->find(fx.m_Member);
        if (s == program_.m_Structures->end() || s->second->m_Poisoned ||
            !ArgsMatchGenerics(s->second->m_Generics, *args)) {
          return false;
        }
        InstantiateType(program_, s->second, nullptr, std::move(*args),
                        use_unit, s->second->m_Span);
        return true;
      }
      if (!program_.m_Enumerations) {
        return false;
      }
      const auto e = program_.m_Enumerations->find(fx.m_Member);
      if (e == program_.m_Enumerations->end() || e->second->m_Poisoned ||
          !ArgsMatchGenerics(e->second->m_Generics, *args)) {
        return false;
      }
      InstantiateType(program_, nullptr, e->second, std::move(*args), use_unit,
                      e->second->m_Span);
      return true;
    }
    case SummaryEffect::Tuple: {
      if (!fx.m_Primary.empty() || !fx.m_Member.empty() || fx.m_Args.size() < 2) {
        return false;
      }
      auto elems = DecodeAllArgs(fx.m_Args);
      if (!elems) {
        return false;
      }
      MakeTuple(program_, use_unit, std::move(*elems), Span{});
      return true;
    }
    case SummaryEffect::ResultShape: {
      if (!fx.m_Primary.empty() || !fx.m_Member.empty() || fx.m_Args.size() != 2) {
        return false;
      }
      auto args = DecodeAllArgs(fx.m_Args);
      if (!args) {
        return false;
      }
      const Type res =
          Type::Result(std::move((*args)[0]), std::move((*args)[1]));
      ResolveResultShape(program_, *use_unit, res, Span{});
      return true;
    }
    case SummaryEffect::DynamicCall: {
      if (fx.m_Primary.empty() || fx.m_Member.empty() || fx.m_Args.size() != 1 ||
          !ifaces_.contains(fx.m_Primary)) {
        return false;
      }
      auto args = DecodeAllArgs(fx.m_Args);
      if (!args) {
        return false;
      }
      const Type& concrete = (*args)[0];
      const std::vector<Type>* inst_args = nullptr;
      if (program_.m_Structures) {
        if (const auto s = program_.m_Structures->find(concrete.m_Name);
            s != program_.m_Structures->end() && s->second->m_InstanceOf) {
          inst_args = &s->second->m_InstanceArgs;
        }
      }
      if (!inst_args && program_.m_Enumerations) {
        if (const auto e = program_.m_Enumerations->find(concrete.m_Name);
            e != program_.m_Enumerations->end() && e->second->m_InstanceOf) {
          inst_args = &e->second->m_InstanceArgs;
        }
      }
      if (!inst_args) {
        return false;
      }
      std::string_view slot_cur = fx.m_Member;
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
        if (!method || method->m_Generics.size() != inst_args->size()) {
          return false;
        }
        PushReplayedCall(unit_idx, caller, method, *inst_args);
      }
      return true;
    }
    case SummaryEffect::GenericCall: {
      if (fx.m_Primary.empty() || fx.m_Member.empty()) {
        return false;
      }
      const Function* caller = FindFn(fx.m_Member).first;
      const auto [callee, owner_idx] = FindFn(fx.m_Primary);
      if (!caller || !callee || owner_idx >= program_.m_Units.size() ||
          callee->m_Generics.size() != fx.m_Args.size()) {
        return false;
      }
      auto args = DecodeAllArgs(fx.m_Args);
      if (!args || !ArgsMatchGenerics(callee->m_Generics, *args)) {
        return false;
      }
      PushReplayedCall(unit_idx, caller, callee, *args);
      if (!callee->m_Builtin) {
        return ReplayGenericCall{callee, std::move(*args), use_unit};
      }
      return true;
    }
    case SummaryEffect::AsyncOperation: {
      if (fx.m_Primary.empty() || !fx.m_Member.empty() || !fx.m_Args.empty()) {
        return false;
      }
      const auto [target, owner_idx] = FindFn(fx.m_Primary);
      if (!target || !target->m_AsyncFunction) {
        return false;
      }
      return ReplayAsyncOperation{owner_idx, target};
    }
    case SummaryEffect::AsyncPoll:
    case SummaryEffect::OperationPoll:
    case SummaryEffect::WriteInstance: {
      if (fx.m_Primary.empty() || fx.m_Member.empty()) {
        return false;
      }
      const Function* caller = FindFn(fx.m_Member).first;
      const auto [target, owner_idx] = FindFn(fx.m_Primary);
      (void)owner_idx;
      if (!caller || !target || target->m_Generics.size() != fx.m_Args.size()) {
        return false;
      }
      auto args = DecodeAllArgs(fx.m_Args);
      if (!args || !ArgsMatchGenerics(target->m_Generics, *args)) {
        return false;
      }
      PushReplayedCall(unit_idx, caller, target, *args);
      return true;
    }
    case SummaryEffect::Closure:
    case SummaryEffect::Diagnostic:
    case SummaryEffect::Registry:
    case SummaryEffect::BorrowDiagnostic:
    case SummaryEffect::Count:
      return false;
  }
  return false;
}

}  // namespace Agni
