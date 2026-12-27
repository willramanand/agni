#pragma once

#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

// The checker and reachability analysis both inspect checked bodies, including
// embedded types, patterns, guards and statements inside expression arms.
namespace Agni::TypedWalk
{
// Diagnostic visitors also need the enclosing source location. Reachability
// visitors only need the type.
template <class OnType>
void VisitType(OnType& onType, const Type& type, Span span)
{
    if constexpr (requires { onType(type, span); })
    {
        onType(type, span);
    }
    else
    {
        onType(type);
    }
}

template <class OnExpr, class OnType>
void WalkPatternImpl(const MatchPattern& pat, OnExpr&& onExpr, OnType&& onType)
{
    if (pat.m_StructType)
    {
        VisitType(onType, *pat.m_StructType, pat.m_Span);
    }
    for (const auto& entry : pat.m_Entries)
    {
        if (entry.m_Sub)
        {
            WalkPatternImpl(*entry.m_Sub, onExpr, onType);
        }
    }
    for (const auto& v : pat.m_Values)
    {
        if (v.m_Low)
        {
            onExpr(*v.m_Low);
        }
        if (v.m_High)
        {
            onExpr(*v.m_High);
        }
    }
}

template <class OnExpr, class OnStmt, class OnType>
void WalkReachExprImpl(const Expr& e, OnExpr&& onExpr, OnStmt&& onStmt, OnType&& onType)
{
    onExpr(e);
    VisitType(onType, e.m_Type, e.m_Span);
    if (e.m_CastType.Present())
    {
        VisitType(onType, e.m_CastType.Get(), e.m_Span);
    }
    if (e.m_BoundArguments)
    {
        for (const auto& arg : *e.m_BoundArguments)
        {
            VisitType(onType, arg, e.m_Span);
        }
    }
    if (e.m_Count)
    {
        WalkReachExprImpl(*e.m_Count, onExpr, onStmt, onType);
    }
    if (e.m_UpdateBase)
    {
        WalkReachExprImpl(*e.m_UpdateBase, onExpr, onStmt, onType);
    }
    for (const auto& a : e.m_Args)
    {
        if (a)
        {
            WalkReachExprImpl(*a, onExpr, onStmt, onType);
        }
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        for (const auto& t : arm->m_Types)
        {
            VisitType(onType, t, arm->m_Span);
        }
        for (const auto& ft : arm->m_FieldTests)
        {
            VisitType(onType, ft.m_Type, arm->m_Span);
        }
        for (const auto& dp : arm->m_DropPaths)
        {
            VisitType(onType, dp.second, arm->m_Span);
        }
        if (arm->m_Pattern)
        {
            WalkPatternImpl(
                *arm->m_Pattern,
                [&](const Expr& ex)
                {
                    WalkReachExprImpl(ex, onExpr, onStmt, onType);
                },
                onType);
        }
        for (const auto& pp : arm->m_PayloadPatterns)
        {
            if (pp)
            {
                WalkPatternImpl(
                    *pp,
                    [&](const Expr& ex)
                    {
                        WalkReachExprImpl(ex, onExpr, onStmt, onType);
                    },
                    onType);
            }
        }
        for (const auto& v : arm->m_Values)
        {
            if (v.m_Low)
            {
                WalkReachExprImpl(*v.m_Low, onExpr, onStmt, onType);
            }
            if (v.m_High)
            {
                WalkReachExprImpl(*v.m_High, onExpr, onStmt, onType);
            }
        }
        if (arm->m_Guard)
        {
            WalkReachExprImpl(*arm->m_Guard, onExpr, onStmt, onType);
        }
        if (arm->m_Expr)
        {
            WalkReachExprImpl(*arm->m_Expr, onExpr, onStmt, onType);
        }
        if (arm->m_Body)
        {
            onStmt(*arm->m_Body);
        }
    }
}

template <class OnExpr, class OnType>
void WalkReachStmtImpl(const Stmt& s, OnExpr&& onExpr, OnType&& onType)
{
    VisitType(onType, s.m_Type, s.m_Span);
    if (s.m_Annotation)
    {
        VisitType(onType, *s.m_Annotation, s.m_Span);
    }
    if (s.m_Destructure)
    {
        VisitType(onType, s.m_Destructure->m_Type, s.m_Span);
    }
    if (s.m_ConstFor)
    {
        VisitType(onType, s.m_ConstFor->m_TargetType, s.m_Span);
        VisitType(onType, s.m_ConstFor->m_FieldType, s.m_Span);
        for (const auto& pt : s.m_ConstFor->m_PrefixTypes)
        {
            VisitType(onType, pt, s.m_Span);
        }
    }
    for (const E* e : {&s.m_Expr, &s.m_Condition, &s.m_Place})
    {
        if (*e)
        {
            WalkReachExprImpl(
                **e, onExpr,
                [&](const Stmt& nested)
                {
                    WalkReachStmtImpl(nested, onExpr, onType);
                },
                onType);
        }
    }
    for (const auto& child : s.m_Statements)
    {
        if (child)
        {
            WalkReachStmtImpl(*child, onExpr, onType);
        }
    }
    for (const S* child : {&s.m_Body, &s.m_Otherwise, &s.m_Init, &s.m_Increment})
    {
        if (*child)
        {
            WalkReachStmtImpl(**child, onExpr, onType);
        }
    }
}
} // namespace Agni::TypedWalk
