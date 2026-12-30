#pragma once

#include <string_view>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "partition/Reachability.hpp"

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
    for (const auto& req : e.m_DynInterface->m_Requirements)
    {
        const auto k_Met = program.m_ConformanceMethods.find({e.m_DynInterface, k_LookupKey, "", req.m_Name});
        if (k_Met != program.m_ConformanceMethods.end() && k_Met->second.first &&
            k_Met->second.first->m_Generics.empty())
        {
            onFn(k_Met->second.first);
        }
    }
}

} // namespace ReachInternal

} // namespace Agni
