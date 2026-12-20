#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni
{

void Instantiator::ClosureCall(Expr& c, Span span)
{
    // d4 slice 2 (D752): an FnOnce-bounded call passes `move f` (args[0] typed F
    // itself).
    const bool k_ByValue = c.m_Args[0]->m_Kind == Expr::Kind::Move;
    const Type k_Target = k_ByValue ? c.m_Args[0]->m_Type : *c.m_Args[0]->m_Type.m_Element;
    // d3 slice 5 (D750): F = `&Fn(A): R` / `&mut FnMut(A): R` -> a vtable slot 0
    // call on the fat reference (as the checker shapes a direct `&Fn` call).
    const bool k_FnReference = k_Target.InterfaceReference() && k_Target.m_Element->FnInterface();
    if (k_Target.FnPointer() || k_FnReference)
    {
        // By value (`&f` / `move f` here) -> `f`; d3 slice 3 `f: &F` -> `*f`.
        if (c.m_Args[0]->m_Kind == Expr::Kind::Borrow || k_ByValue)
        {
            auto callee = std::move(c.m_Args[0]->m_Args[0]);
            c.m_Args[0] = std::move(callee);
        }
        else
        {
            auto deref = MakeExpr();
            deref->m_Kind = Expr::Kind::Dereference;
            deref->m_Span = c.m_Args[0]->m_Span;
            deref->m_Type = k_Target;
            deref->m_IsPlace = true;
            deref->m_Args.push_back(std::move(c.m_Args[0]));
            c.m_Args[0] = std::move(deref);
        }
        c.m_LinkName.Clear();
        c.m_DynSlot = k_FnReference ? 0 : Expr::k_FnPointerSlot;
        c.m_DynInterface = nullptr;
        return;
    }
    const Structure* found = k_Target.m_Form == Type::Form::Named ? FindStructureSv(k_Target.m_Name.Str()) : nullptr;
    if (!found || !found->m_Closure)
    {
        Fail(m_CurrentUnit, "E0102",
             "internal: a closure-bound call in a generic instance got " + DisplayDiagnosticType(m_Program, k_Target),
             span);
        return;
    }
    const Function& closure = *found->m_Closure;
    // `move f` on an Fn / FnMut closure type: its fn takes the env by reference,
    // so the call borrows `f` (dropped at its scope end as usual); an FnOnce env
    // stays by value.
    if (k_ByValue && !found->m_ClosureOnce)
    {
        c.m_Args[0]->m_Kind = Expr::Kind::Borrow;
        c.m_Args[0]->m_Text = found->m_ClosureMutable ? "&mut" : "&";
        c.m_Args[0]->m_Type = found->m_ClosureMutable ? Type::Compose(Type::Form::MutableReference, k_Target)
                                                      : Type::Compose(Type::Form::SharedReference, k_Target);
        // The FnOnce bound gave up `f` (owned here, its last use), so an FnMut
        // env's
        // `&mut f` is fine on an immutable binding (`f: F`): the D115 recheck
        // borrows it.
        if (found->m_ClosureMutable)
        {
            for (Expr* place = c.m_Args[0]->m_Args[0].Get(); place;
                 place = place->m_Kind == Expr::Kind::Member ? place->m_Args[0].Get() : nullptr)
            {
                place->m_MutablePlace = true;
            }
        }
    }
    c.m_Text = closure.m_Name;
    c.m_LinkName = ClosureLink(*found, span, &c);
    c.m_DynSlot = -1;
}

auto Instantiator::ClosureLink(const Structure& env, Span span, Expr* callSite) -> std::string
{
    const Function& closure = *env.m_Closure;
    if (closure.m_Generics.empty() || !env.m_InstanceOf)
    {
        NoteCallee(closure.m_LinkName);
        return closure.m_LinkName;
    }
    const auto k_Call = std::make_shared<InstanceCall>();
    k_Call->m_Generic = &closure;
    k_Call->m_Args = env.m_InstanceArgs;
    auto link = InstanceLinkName(closure.m_LinkName, k_Call->m_Args);
    if (callSite)
    {
        callSite->m_InstanceCall = k_Call;
    }
    QueueCallee(k_Call, span);
    return link;
}

auto Instantiator::FnVtable(E c) -> E
{
    const Type k_Concrete = *c->m_Args[0]->m_Type.m_Element;
    const Type& sig = *c->m_Type.m_Element;
    if (k_Concrete.OwnedClosure())
    {
        // A borrow of an erased owner loads the existing vtable at runtime.
        return c;
    }
    if (k_Concrete.FnPointer())
    {
        c->m_LinkName = std::string(k_FnPointerVtable);
        return c;
    }
    if (k_Concrete.InterfaceReference())
    {
        if (k_Concrete != c->m_Type)
        {
            Fail(m_CurrentUnit, "E0901",
                 "a `" + DisplayDiagnosticType(m_Program, k_Concrete) + "` through a bounded `&F` as `" +
                     DisplayDiagnosticType(m_Program, c->m_Type) + "` is not implemented yet; pass it as `f: F`",
                 c->m_Span);
            return c;
        }
        auto deref = MakeExpr();
        deref->m_Kind = Expr::Kind::Dereference;
        deref->m_Span = c->m_Span;
        deref->m_Type = k_Concrete;
        deref->m_IsPlace = true;
        deref->m_Args.push_back(std::move(c->m_Args[0]));
        return deref;
    }
    const Structure* found =
        k_Concrete.m_Form == Type::Form::Named ? FindStructureSv(k_Concrete.m_Name.Str()) : nullptr;
    if (!found || !found->m_Closure)
    {
        Fail(m_CurrentUnit, "E0102",
             "internal: a bounded `&F` as `&Fn` in a generic instance got " +
                 DisplayDiagnosticType(m_Program, k_Concrete),
             c->m_Span);
        return c;
    }
    c->m_LinkName = "crux_vt$" + k_Concrete.m_Name.Str() + '$' + sig.m_Name.Str().substr(0, sig.m_Name.Str().find('('));
    c->m_FieldNames = {ClosureLink(*found, c->m_Span)};
    return c;
}

auto Instantiator::CloneNode(const Expr& e) -> E
{
    auto c = MakeExpr();
    c->m_Kind = e.m_Kind;
    c->m_Span = e.m_Span;
    c->m_Text = e.m_Text;
    return c;
}

} // namespace Agni
