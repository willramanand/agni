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

namespace Agni
{

namespace
{
auto ArgsMatchGenerics(const std::vector<GenericParam>& generics, const std::vector<Type>& args) -> bool
{
    if (generics.size() != args.size())
    {
        return false;
    }
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (IsConstArgument(args[i]) != static_cast<bool>(generics[i].m_ConstType))
        {
            return false;
        }
    }
    return true;
}

} // namespace

EffectReplay::EffectReplay(Program& program, std::vector<Calls>& unitCalls, CallsByFunction& functionCalls)
    : m_Program(program), m_UnitCalls(unitCalls), m_FunctionCalls(functionCalls)
{
    for (size_t ui = 0; ui < m_Program.m_Units.size(); ++ui)
    {
        const auto& u = m_Program.m_Units[ui];
        for (auto& fn : u->m_Module.m_Functions)
        {
            if (!fn.m_LinkName.empty())
            {
                m_Fns.emplace(fn.m_LinkName, std::pair{&fn, ui});
            }
        }
        for (const auto& fp : u->m_Module.m_SynthesizedMethods)
        {
            if (fp && !fp->m_LinkName.empty())
            {
                m_Fns.emplace(fp->m_LinkName, std::pair{fp.get(), ui});
            }
        }
        for (const auto& iface : u->m_Module.m_Interfaces)
        {
            m_Ifaces.emplace(iface.m_ModuleName + '.' + iface.m_Name, &iface);
        }
    }
}

auto EffectReplay::FindFn(const std::string& linkName) -> std::pair<Function*, size_t>
{
    while (m_IndexedAsyncPolls < m_Program.m_AsyncPolls.size())
    {
        const auto& poll = m_Program.m_AsyncPolls[m_IndexedAsyncPolls++];
        if (poll && !poll->m_LinkName.empty())
        {
            m_Fns.emplace(poll->m_LinkName, std::pair{poll.get(), SIZE_MAX});
        }
    }
    const auto k_Found = m_Fns.find(linkName);
    return k_Found != m_Fns.end() ? k_Found->second : std::pair<Function*, size_t>{nullptr, SIZE_MAX};
}

void EffectReplay::PushReplayedCall(size_t unitIdx, const Function* caller, const Function* callee,
                                    const std::vector<Type>& args)
{
    if (!callee || callee->m_Builtin)
    {
        return;
    }
    auto call = std::make_shared<InstanceCall>();
    call->m_Generic = callee;
    call->m_Args = args;
    if (caller)
    {
        m_FunctionCalls[caller].push_back(std::move(call));
    }
    else if (unitIdx < m_UnitCalls.size())
    {
        m_UnitCalls[unitIdx].push_back(std::move(call));
    }
}

auto EffectReplay::Apply(const RecordedEffect& fx, size_t unitIdx) -> ReplayAction
{
    if (unitIdx >= m_Program.m_Units.size())
    {
        return false;
    }
    Unit* const k_UseUnit = m_Program.m_Units[unitIdx].get();

    switch (fx.m_Kind)
    {
    case SummaryEffect::TypeInstance:
    {
        if ((fx.m_Primary != "S" && fx.m_Primary != "E") || fx.m_Member.empty())
        {
            return false;
        }
        auto args = DecodeAllArgs(fx.m_Args);
        if (!args)
        {
            return false;
        }
        if (fx.m_Primary == "S")
        {
            if (!m_Program.m_Structures)
            {
                return false;
            }
            const auto k_S = m_Program.m_Structures->find(fx.m_Member);
            if (k_S == m_Program.m_Structures->end() || k_S->second->m_Poisoned ||
                !ArgsMatchGenerics(k_S->second->m_Generics, *args))
            {
                return false;
            }
            InstantiateType(m_Program, k_S->second, nullptr, std::move(*args), k_UseUnit, k_S->second->m_Span);
            return true;
        }
        if (!m_Program.m_Enumerations)
        {
            return false;
        }
        const auto k_E = m_Program.m_Enumerations->find(fx.m_Member);
        if (k_E == m_Program.m_Enumerations->end() || k_E->second->m_Poisoned ||
            !ArgsMatchGenerics(k_E->second->m_Generics, *args))
        {
            return false;
        }
        InstantiateType(m_Program, nullptr, k_E->second, std::move(*args), k_UseUnit, k_E->second->m_Span);
        return true;
    }
    case SummaryEffect::Tuple:
    {
        if (!fx.m_Primary.empty() || !fx.m_Member.empty() || fx.m_Args.size() < 2)
        {
            return false;
        }
        auto elems = DecodeAllArgs(fx.m_Args);
        if (!elems)
        {
            return false;
        }
        MakeTuple(m_Program, k_UseUnit, std::move(*elems), Span{});
        return true;
    }
    case SummaryEffect::ResultShape:
    {
        if (!fx.m_Primary.empty() || !fx.m_Member.empty() || fx.m_Args.size() != 2)
        {
            return false;
        }
        auto args = DecodeAllArgs(fx.m_Args);
        if (!args)
        {
            return false;
        }
        const Type k_Res = Type::Result(std::move((*args)[0]), std::move((*args)[1]));
        ResolveResultShape(m_Program, *k_UseUnit, k_Res, Span{});
        return true;
    }
    case SummaryEffect::DynamicCall:
    {
        if (fx.m_Primary.empty() || fx.m_Member.empty() || fx.m_Args.size() != 1 || !m_Ifaces.contains(fx.m_Primary))
        {
            return false;
        }
        auto args = DecodeAllArgs(fx.m_Args);
        if (!args)
        {
            return false;
        }
        const Type& concrete = (*args)[0];
        const std::vector<Type>* instArgs = nullptr;
        if (m_Program.m_Structures)
        {
            if (const auto k_S = m_Program.m_Structures->find(concrete.m_Name);
                k_S != m_Program.m_Structures->end() && k_S->second->m_InstanceOf)
            {
                instArgs = &k_S->second->m_InstanceArgs;
            }
        }
        if (!instArgs && m_Program.m_Enumerations)
        {
            if (const auto k_E = m_Program.m_Enumerations->find(concrete.m_Name);
                k_E != m_Program.m_Enumerations->end() && k_E->second->m_InstanceOf)
            {
                instArgs = &k_E->second->m_InstanceArgs;
            }
        }
        if (!instArgs)
        {
            return false;
        }
        std::string_view slotCur = fx.m_Member;
        const auto k_CallerName = TakeLenPrefixed(slotCur);
        if (!k_CallerName || k_CallerName->empty() || slotCur.empty())
        {
            return false;
        }
        const Function* caller = FindFn(std::string(*k_CallerName)).first;
        if (!caller)
        {
            return false;
        }
        while (!slotCur.empty())
        {
            const auto k_SlotName = TakeLenPrefixed(slotCur);
            if (!k_SlotName || k_SlotName->empty())
            {
                return false;
            }
            const auto [k_Method, k_OwnerIdx] = FindFn(std::string(*k_SlotName));
            (void)k_OwnerIdx;
            if (!k_Method || k_Method->m_Generics.size() != instArgs->size())
            {
                return false;
            }
            PushReplayedCall(unitIdx, caller, k_Method, *instArgs);
        }
        return true;
    }
    case SummaryEffect::GenericCall:
    {
        if (fx.m_Primary.empty() || fx.m_Member.empty())
        {
            return false;
        }
        const Function* caller = FindFn(fx.m_Member).first;
        const auto [k_Callee, k_OwnerIdx] = FindFn(fx.m_Primary);
        if (!caller || !k_Callee || (k_OwnerIdx >= m_Program.m_Units.size() && !k_Callee->m_AsyncBody) ||
            k_Callee->m_Generics.size() != fx.m_Args.size())
        {
            return false;
        }
        auto args = DecodeAllArgs(fx.m_Args);
        if (!args || !ArgsMatchGenerics(k_Callee->m_Generics, *args))
        {
            return false;
        }
        PushReplayedCall(unitIdx, caller, k_Callee, *args);
        if (!k_Callee->m_Builtin)
        {
            return ReplayGenericCall{k_Callee, std::move(*args), k_UseUnit};
        }
        return true;
    }
    case SummaryEffect::AsyncOperation:
    {
        if (fx.m_Primary.empty() || !fx.m_Member.empty() || !fx.m_Args.empty())
        {
            return false;
        }
        const auto [k_Target, k_OwnerIdx] = FindFn(fx.m_Primary);
        if (!k_Target || !k_Target->m_AsyncFunction)
        {
            return false;
        }
        return ReplayAsyncOperation{k_OwnerIdx, k_Target};
    }
    case SummaryEffect::AsyncPoll:
    case SummaryEffect::OperationPoll:
    case SummaryEffect::WriteInstance:
    {
        if (fx.m_Primary.empty() || fx.m_Member.empty())
        {
            return false;
        }
        const Function* caller = FindFn(fx.m_Member).first;
        const auto [k_Target, k_OwnerIdx] = FindFn(fx.m_Primary);
        (void)k_OwnerIdx;
        if (!caller || !k_Target || k_Target->m_Generics.size() != fx.m_Args.size())
        {
            return false;
        }
        auto args = DecodeAllArgs(fx.m_Args);
        if (!args || !ArgsMatchGenerics(k_Target->m_Generics, *args))
        {
            return false;
        }
        PushReplayedCall(unitIdx, caller, k_Target, *args);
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

} // namespace Agni
