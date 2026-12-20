#pragma once

#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni
{

inline auto IsOwnedInterfaceType(const Type& t) -> bool
{
    return t.m_Form == Type::Form::Owner && t.m_Element && t.m_Element->m_Form == Type::Form::Interface;
}

inline auto ReturnMovePlace(const Expr& e) -> bool
{
    const Expr* root = &e;
    while (root->m_Kind == Expr::Kind::Member)
    {
        if (root->m_Args.empty() || !root->m_Args[0])
        {
            return false;
        }
        root = root->m_Args[0].Get();
        if (root->m_Type.Reference() || root->m_Type.m_Form == Type::Form::Owner)
        {
            return false;
        }
    }
    return root->m_Kind == Expr::Kind::Name && root->m_Symbol >= 0 && root->m_LinkName.Empty();
}

template <typename ExprPtr, typename Fn>
inline void VisitReturnMoveTargets(ExprPtr& e, Fn&& fn)
{
    if (!e)
    {
        return;
    }
    if (e->m_Kind == Expr::Kind::Match)
    {
        for (auto& arm : e->m_Arms)
        {
            if (arm && arm->m_Expr)
            {
                VisitReturnMoveTargets(arm->m_Expr, fn);
            }
        }
        return;
    }
    const bool k_InterfaceCast =
        e->m_Kind == Expr::Kind::Cast && (e->m_Type.InterfaceReference() || IsOwnedInterfaceType(e->m_Type));
    if (e->m_Kind == Expr::Kind::Present || k_InterfaceCast ||
        (e->m_Kind == Expr::Kind::Variant && e->m_ResultConstructor) ||
        (e->m_Kind == Expr::Kind::Try && e->m_Text == "$return"))
    {
        if (!e->m_Args.empty())
        {
            VisitReturnMoveTargets(e->m_Args[0], fn);
        }
        return;
    }
    fn(e);
}

} // namespace Agni
