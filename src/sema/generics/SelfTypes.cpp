#include "sema/generics/SelfTypes.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/conformance/InterfaceGraph.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/types/Resolve.hpp"
#include "source/Span.hpp"

namespace Agni
{

// R9 step 1: `Self` / `Self.Name` inside a requirement's type arguments
// (`Poll<Self.Output>`) resolve with `Self` as one more type parameter, bound
// by `interface`, whose type is `self` (a bound parameter `T` -> projections
// `T.Name`).
auto SpellsSelf(const Type& t) -> bool
{
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        return std::ranges::any_of(*t.m_Params, SpellsSelf);
    }
    if (t.m_Form == Type::Form::Named)
    {
        return t.m_Name == "Self" || t.m_Name.StartsWith("Self.") ||
               (t.m_Args && std::ranges::any_of(*t.m_Args,
                                                [](const auto& a)
                                                {
                                                    return SpellsSelf(a.m_Type);
                                                }));
    }
    return (t.m_Element && SpellsSelf(*t.m_Element)) || (t.m_Error && SpellsSelf(*t.m_Error));
}
auto ResolveSelfArgs(Program& program, Unit& unit, const Interface* interface, const Type& want, const Type& self,
                     Span span) -> Type
{
    std::vector<GenericParam> scope;
    if (const auto* activeParams = ActiveTypeParameters(program))
    {
        scope = *activeParams;
    }
    GenericParam standIn;
    standIn.m_Name = "Self";
    standIn.m_Type = self;
    if (interface)
    {
        standIn.m_Interfaces.emplace_back(&unit, interface);
        for (const auto& ancestor : CollectTransitiveParents(*interface, {}, program))
        {
            if (ancestor.m_Interface)
            {
                if (Unit* owner = FindInterfaceUnit(program, *ancestor.m_Interface))
                {
                    standIn.m_Interfaces.emplace_back(owner, ancestor.m_Interface);
                }
            }
        }
    }
    scope.push_back(std::move(standIn));
    const TypeParameters k_Guard(program, scope);
    return ResolveType(program, unit, want, span);
}
auto AsyncRequirementBorrows(Program& program, Unit* owner, const Interface& interface, const Function& r) -> bool
{
    if (interface.m_Poisoned)
    {
        return false;
    }
    const TypeParameters k_Scope(program, interface.m_Generics);
    const auto k_PartBorrows = [&](const auto& self, const Type& t) -> bool
    {
        if (t.ContainsBorrow())
        {
            return true;
        }
        if (!SpellsSelf(t))
        {
            if (!owner)
            {
                return false;
            }
            const Type k_Resolved = ResolveType(program, *owner, t, r.m_Span);
            if (HasThreadBail())
            {
                return false;
            }
            return k_Resolved.ContainsBorrow();
        }
        if (t.m_Form == Type::Form::Named)
        {
            if (t.m_Name.StartsWith("Self."))
            {
                const auto k_Aname = t.m_Name.Str().substr(5);
                return k_Aname.ends_with(".Op") || std::ranges::any_of(interface.m_Types,
                                                                       [&](const auto& a)
                                                                       {
                                                                           return a.m_Name == k_Aname && a.m_Ref;
                                                                       });
            }
            if (!owner || !t.m_Args)
            {
                return false;
            }
            const Type k_Resolved = ResolveSelfArgs(program, *owner, &interface, t,
                                                    ScopedParameter(*owner, interface.m_Span, "Self"), r.m_Span);
            if (HasThreadBail())
            {
                return false;
            }
            return k_Resolved.ContainsBorrow();
        }
        if (t.m_Form == Type::Form::Tuple && t.m_Params)
        {
            for (const Type& elem : *t.m_Params)
            {
                const bool k_Borrows = self(self, elem);
                if (HasThreadBail())
                {
                    return false;
                }
                if (k_Borrows)
                {
                    return true;
                }
            }
            return false;
        }
        if (t.m_Form == Type::Form::Result)
        {
            if (t.m_Element)
            {
                const bool k_Borrows = self(self, *t.m_Element);
                if (HasThreadBail())
                {
                    return false;
                }
                if (k_Borrows)
                {
                    return true;
                }
            }
            if (t.m_Error)
            {
                const bool k_Borrows = self(self, *t.m_Error);
                if (HasThreadBail())
                {
                    return false;
                }
                if (k_Borrows)
                {
                    return true;
                }
            }
            return false;
        }
        return t.m_Element && self(self, *t.m_Element);
    };
    for (const Parameter& rp : r.m_Parameters)
    {
        const bool k_Borrows = k_PartBorrows(k_PartBorrows, rp.m_Type);
        if (HasThreadBail())
        {
            return false;
        }
        if (k_Borrows)
        {
            return true;
        }
    }
    return false;
}
void AppendAsyncOpProjections(Program& program, GenericParam& ownerParam, const Type& selfType, Unit* owner,
                              const Interface& interface, Span span, const std::string& prefix)
{
    const auto* operation = program.LangInterface(LangItem::Operation);
    Unit* opUnit = nullptr;
    if (operation)
    {
        for (const auto& u : program.m_Units)
        {
            if (u->m_Module.m_Name == operation->m_ModuleName)
            {
                opUnit = u.get();
                break;
            }
        }
    }
    for (const auto& req : interface.m_Requirements)
    {
        if (!req.m_AsyncFunction)
        {
            continue;
        }
        GenericParam q;
        q.m_Name = prefix + req.m_Name + ".Op";
        q.m_Span = span;
        const bool k_Borrows = AsyncRequirementBorrows(program, owner, interface, req);
        if (HasThreadBail())
        {
            return;
        }
        q.m_Type = ProjectionType(selfType, req.m_Name + ".Op", k_Borrows);
        if (operation && opUnit)
        {
            q.m_Interfaces.emplace_back(opUnit, operation);
        }
        ownerParam.m_Projections.push_back(std::move(q));
    }
}

} // namespace Agni
