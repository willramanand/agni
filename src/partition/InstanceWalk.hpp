#pragma once

#include "model/Arena.hpp"
#include "model/Ast.hpp"

namespace Agni
{

template <class F>
void WalkExpr(const Expr& e, F& visit);
template <class F>
void WalkStmt(const Stmt& s, F& visit)
{
    // A visitor that also takes statements sees each one (declared types: `let x:
    // T`).
    if constexpr (requires { visit(s); })
    {
        visit(s);
    }
    for (const E* e : {&s.m_Expr, &s.m_Condition, &s.m_Place})
    {
        if (*e)
        {
            WalkExpr(**e, visit);
        }
    }
    for (const auto& child : s.m_Statements)
    {
        WalkStmt(*child, visit);
    }
    for (const S* child : {&s.m_Body, &s.m_Otherwise, &s.m_Init, &s.m_Increment})
    {
        if (*child)
        {
            WalkStmt(**child, visit);
        }
    }
}
template <class F>
void WalkExpr(const Expr& e, F& visit)
{
    visit(e);
    for (const auto& a : e.m_Args)
    {
        WalkExpr(*a, visit);
    }
    if (e.m_UpdateBase)
    {
        WalkExpr(*e.m_UpdateBase, visit);
    }
    for (const auto& arm : e.m_Arms)
    {
        for (const auto& v : arm->m_Values)
        {
            if (v.m_Low)
            {
                WalkExpr(*v.m_Low, visit);
            }
            if (v.m_High)
            {
                WalkExpr(*v.m_High, visit);
            }
        }
        if (arm->m_Guard)
        {
            WalkExpr(*arm->m_Guard, visit);
        }
        if (arm->m_Expr)
        {
            WalkExpr(*arm->m_Expr, visit);
        }
        if (arm->m_Body)
        {
            WalkStmt(*arm->m_Body, visit);
        }
    }
}

} // namespace Agni
