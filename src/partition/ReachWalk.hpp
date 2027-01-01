#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "partition/Reachability.hpp"
#include "sema/generics/SelfTypes.hpp"

namespace Agni
{

namespace ReachInternal
{
template <class OnName>
auto CollectConcreteNominalsImpl(const Type& t, OnName&& onName) -> bool
{
    // Fast-path primitive leaf types (i32, u64, bool, void, ...): never in
    // structures/enumerations.
    if (t.m_Form == Type::Form::Named && !t.m_Element && !t.m_Error && !t.m_Params)
    {
        const std::string_view k_Sv = t.m_Name.Str();
        if (k_Sv.empty() || (k_Sv[0] != '(' && k_Sv.find('.') == std::string_view::npos))
        {
            return false;
        }
        if (!(t.m_Traits && t.m_Traits->m_Parametric))
        {
            onName(k_Sv);
            return false;
        }
        return true;
    }
    bool parametric = t.m_Form == Type::Form::Parameter || (t.m_Traits && t.m_Traits->m_Parametric) ||
                      (t.m_Form == Type::Form::Array && t.m_LengthExpr != nullptr);
    if (t.m_Element && CollectConcreteNominalsImpl(*t.m_Element, onName))
    {
        parametric = true;
    }
    if (t.m_Error && CollectConcreteNominalsImpl(*t.m_Error, onName))
    {
        parametric = true;
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            if (CollectConcreteNominalsImpl(p, onName))
            {
                parametric = true;
            }
        }
    }
    if (!parametric && t.m_Form == Type::Form::Named && !t.m_Name.Empty() && t.m_Name != "void")
    {
        onName(std::string_view(t.m_Name.Str()));
    }
    return parametric;
}

inline auto RequirementHasVtableSlot(const Function& r) -> bool
{
    if (r.m_AsyncFunction || r.m_AssociatedSyntax || r.m_Parameters.empty() || r.m_Parameters[0].m_Name != "self")
    {
        return false;
    }
    const auto& receiver = r.m_Parameters[0].m_Type;
    if (!receiver.Reference() || !receiver.m_Element || receiver.m_Element->m_Form != Type::Form::Named ||
        receiver.m_Element->m_Name != "Self")
    {
        return false;
    }
    if (!r.m_Generics.empty())
    {
        return false;
    }
    for (size_t i = 1; i < r.m_Parameters.size(); ++i)
    {
        if (SpellsSelf(r.m_Parameters[i].m_Type))
        {
            return false;
        }
    }
    return !SpellsSelf(r.m_Result);
}

template <class OnFn>
void ForEachDynConformanceMethod(const Program& program, const Expr& e, OnFn&& onFn)
{
    if (e.m_Kind != Expr::Kind::Cast || !e.m_DynInterface || e.m_Args.empty() || !e.m_Args[0] ||
        !e.m_Args[0]->m_Type.m_Element)
    {
        return;
    }
    const Type& concrete = *e.m_Args[0]->m_Type.m_Element;
    if (concrete.m_Form != Type::Form::Named || TypeMentionsAnyParameter(concrete))
    {
        return;
    }
    std::string_view key = concrete.m_Name.Str();
    if (program.m_Structures)
    {
        if (const auto k_S = program.m_Structures->find(concrete.m_Name);
            k_S != program.m_Structures->end() && k_S->second->m_InstanceOf)
        {
            key = k_S->second->m_InstanceOf->m_Type.m_Name.Str();
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto k_En = program.m_Enumerations->find(concrete.m_Name);
            k_En != program.m_Enumerations->end() && k_En->second->m_InstanceOf)
        {
            key = k_En->second->m_InstanceOf->m_Type.m_Name.Str();
        }
    }
    const std::string k_LookupKey(key);
    const Interface* iface = e.m_DynInterface;
    const bool k_HasEffective = !iface->m_EffectiveSlots.empty();
    const size_t k_SlotCount = k_HasEffective ? iface->m_EffectiveSlots.size() : iface->m_Requirements.size();
    const bool k_HaveFieldSlots = e.m_FieldNames.size() == k_SlotCount;
    for (size_t i = 0; i < k_SlotCount; ++i)
    {
        if (k_HaveFieldSlots && e.m_FieldNames[i].empty())
        {
            continue;
        }
        const Interface* slotInterface = iface;
        size_t reqIndex = i;
        const std::vector<Type>* slotArgs = nullptr;
        if (k_HasEffective)
        {
            slotInterface = iface->m_EffectiveSlots[i].m_Interface;
            reqIndex = iface->m_EffectiveSlots[i].m_RequirementIndex;
            slotArgs = &iface->m_EffectiveSlots[i].m_Args;
        }
        if (!slotInterface || reqIndex >= slotInterface->m_Requirements.size())
        {
            continue;
        }
        const auto& req = slotInterface->m_Requirements[reqIndex];
        if (!RequirementHasVtableSlot(req))
        {
            continue;
        }
        const std::vector<Type> k_NoArgs;
        const std::string k_SlotSpec =
            slotInterface->m_Generics.empty()
                ? std::string{}
                : BoundArgumentsText(*slotInterface, slotArgs ? *slotArgs : k_NoArgs, concrete);
        auto met = program.m_ConformanceMethods.find({slotInterface, k_LookupKey, k_SlotSpec, req.m_Name});
        if (met == program.m_ConformanceMethods.end() && slotInterface != iface)
        {
            const std::string k_ChildSpec =
                iface->m_Generics.empty() ? std::string{} : BoundArgumentsText(*iface, k_NoArgs, concrete);
            met = program.m_ConformanceMethods.find({iface, k_LookupKey, k_ChildSpec, req.m_Name});
        }
        if (met != program.m_ConformanceMethods.end() && met->second.first && met->second.first->m_Generics.empty())
        {
            onFn(met->second.first);
        }
    }
}

} // namespace ReachInternal

} // namespace Agni
