#include "sema/generics/SelfTypes.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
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

namespace
{
auto ActiveAsyncReqs() -> std::vector<std::pair<const Interface*, const Function*>>&
{
    thread_local std::vector<std::pair<const Interface*, const Function*>> active;
    return active;
}

struct ActiveAsyncReqGuard
{
    bool m_Entered = false;
    ActiveAsyncReqGuard(const Interface* iface, const Function* req)
    {
        auto& active = ActiveAsyncReqs();
        for (const auto& entry : active)
        {
            if (entry.first == iface && entry.second == req)
            {
                return;
            }
        }
        active.emplace_back(iface, req);
        m_Entered = true;
    }
    ActiveAsyncReqGuard(const ActiveAsyncReqGuard&) = delete;
    auto operator=(const ActiveAsyncReqGuard&) -> ActiveAsyncReqGuard& = delete;
    ~ActiveAsyncReqGuard()
    {
        if (m_Entered)
        {
            ActiveAsyncReqs().pop_back();
        }
    }
};

void ApplyParamTraits(GenericParam& p)
{
    if (p.m_Type.m_Form != Type::Form::Parameter)
    {
        return;
    }
    if (!p.m_CopyBound && !p.m_PlainBound && !p.m_ShareBound && !p.m_TransferBound && !p.m_ReloadSafeBound &&
        !p.m_LinearBound && !p.m_Ref && (!p.m_FnSignature || p.m_TransferBound || p.m_OwnedBound))
    {
        return;
    }
    p.m_Type.m_Traits = std::make_shared<TypeTraits>();
    p.m_Type.m_Traits->m_Copyable = !p.m_LinearBound && (p.m_CopyBound || p.m_PlainBound);
    p.m_Type.m_Traits->m_Linear = p.m_LinearBound;
    p.m_Type.m_Traits->m_LinearRoot = p.m_LinearBound;
    p.m_Type.m_Traits->m_Plain = p.m_PlainBound;
    p.m_Type.m_Traits->m_Share = p.m_ShareBound;
    p.m_Type.m_Traits->m_Transfer = p.m_TransferBound;
    p.m_Type.m_Traits->m_ReloadSafe = p.m_ReloadSafeBound;
    p.m_Type.m_Traits->m_Borrows = p.m_Ref || (p.m_FnSignature && !p.m_TransferBound && !p.m_OwnedBound);
    p.m_Type.m_Traits->m_MutableBorrows = p.m_Type.m_Traits->m_Borrows && !p.m_Type.m_Traits->m_Copyable;
    p.m_Type.m_Traits->m_ZeroValid = false;
}
} // namespace

// R9 step 1: `Self` / `Self.Name` inside a requirement's type arguments
// (`Poll<Self.Output>`) resolve with `Self` as one more type parameter, bound
// by `interface`, whose type is `self` (a bound parameter `T` -> projections
// `T.Name`).
auto SpellsSelf(const Type& t) -> bool
{
    if (t.m_Params && (t.m_Form == Type::Form::Tuple || t.SignatureLeaf() || t.IsTupleType()) &&
        std::ranges::any_of(*t.m_Params, SpellsSelf))
    {
        return true;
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
auto AsyncRequirementBorrows(Program& program, Unit* owner, const Interface& interface, const Function& r,
                             bool receiverBorrows) -> bool
{
    if (interface.m_Poisoned)
    {
        return false;
    }
    const ActiveAsyncReqGuard k_Guard(&interface, &r);
    if (!k_Guard.m_Entered)
    {
        return false;
    }
    std::vector<GenericParam> scope = interface.m_Generics;
    if (owner)
    {
        for (auto& g : scope)
        {
            if (g.m_Type.m_Form != Type::Form::Parameter)
            {
                g.m_Type = ScopedParameter(*owner, interface.m_Span, g.m_Name);
            }
            ApplyParamTraits(g);
        }
    }
    for (const auto& mg : r.m_Generics)
    {
        GenericParam gp = mg;
        if (owner && gp.m_Type.m_Form != Type::Form::Parameter)
        {
            gp.m_Type = ScopedParameter(*owner, r.m_Span, gp.m_Name);
        }
        ApplyParamTraits(gp);
        const auto k_Existing = std::ranges::find_if(scope,
                                                     [&](const GenericParam& g)
                                                     {
                                                         return g.m_Name == gp.m_Name;
                                                     });
        if (k_Existing != scope.end())
        {
            *k_Existing = std::move(gp);
        }
        else
        {
            scope.push_back(std::move(gp));
        }
    }
    const TypeParameters k_Scope(program, scope);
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
                const auto k_CheckInterface = [&](Unit* curOwner, const Interface& cur) -> bool
                {
                    if (cur.m_Poisoned)
                    {
                        return false;
                    }
                    bool declared = false;
                    for (const auto& a : cur.m_Types)
                    {
                        if (a.m_Name == k_Aname)
                        {
                            declared = true;
                            if (a.m_Ref)
                            {
                                return true;
                            }
                        }
                    }
                    if (!declared && k_Aname.ends_with(".Op"))
                    {
                        const std::string_view k_Method = std::string_view(k_Aname).substr(0, k_Aname.size() - 3);
                        for (const auto& req : cur.m_Requirements)
                        {
                            if (req.m_Name == k_Method && req.m_AsyncFunction)
                            {
                                return AsyncRequirementBorrows(program, curOwner, cur, req, receiverBorrows);
                            }
                        }
                    }
                    return false;
                };
                if (k_CheckInterface(owner, interface) || HasThreadBail())
                {
                    return !HasThreadBail();
                }
                for (const auto& ancestor : CollectTransitiveParents(interface, {}, program))
                {
                    if (!ancestor.m_Interface || ancestor.m_Interface->m_Poisoned)
                    {
                        continue;
                    }
                    Unit* parentOwner = FindInterfaceUnit(program, *ancestor.m_Interface);
                    if (k_CheckInterface(parentOwner, *ancestor.m_Interface))
                    {
                        return true;
                    }
                    if (HasThreadBail())
                    {
                        return false;
                    }
                }
                return false;
            }
            if (t.m_Name == "Self" && !t.m_Args)
            {
                return receiverBorrows;
            }
            if (!owner || !t.m_Args)
            {
                return false;
            }
            Type selfType = ScopedParameter(*owner, interface.m_Span, "Self");
            if (receiverBorrows)
            {
                selfType.m_Traits = std::make_shared<TypeTraits>();
                selfType.m_Traits->m_Borrows = true;
            }
            const Type k_Resolved = ResolveSelfArgs(program, *owner, &interface, t, selfType, r.m_Span);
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
        if (t.m_Form == Type::Form::FnPointer || t.m_Form == Type::Form::Pointer ||
            t.m_Form == Type::Form::ConstPointer)
        {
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
                              const Interface& interface, Span span, const std::string& prefix, bool receiverBorrows)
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
        const bool k_Borrows = AsyncRequirementBorrows(program, owner, interface, req, receiverBorrows);
        if (HasThreadBail())
        {
            return;
        }
        q.m_Ref = k_Borrows;
        q.m_Type = ProjectionType(selfType, req.m_Name + ".Op", k_Borrows);
        if (operation && opUnit)
        {
            q.m_Interfaces.emplace_back(opUnit, operation);
        }
        ownerParam.m_Projections.push_back(std::move(q));
    }
}

} // namespace Agni
