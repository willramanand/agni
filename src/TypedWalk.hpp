#pragma once

#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

// The checker and reachability analysis both inspect checked bodies, including
// embedded types, patterns, guards and statements inside expression arms.
namespace Agni::typed_walk {
// Diagnostic visitors also need the enclosing source location. Reachability
// visitors only need the type.
template <class OnType> void visit_type(OnType& on_type, const Type& type, Span span) {
    if constexpr (requires { on_type(type, span); }) {
        on_type(type, span);
    } else {
        on_type(type);
    }
}

template <class OnExpr, class OnType>
void walk_pattern_impl(const MatchPattern& pat, OnExpr&& on_expr, OnType&& on_type) {
    if (pat.m_StructType) {
        visit_type(on_type, *pat.m_StructType, pat.m_Span);
    }
    for (const auto& entry : pat.m_Entries) {
        if (entry.m_Sub) {
            walk_pattern_impl(*entry.m_Sub, on_expr, on_type);
        }
    }
    for (const auto& v : pat.m_Values) {
        if (v.m_Low) {
            on_expr(*v.m_Low);
        }
        if (v.m_High) {
            on_expr(*v.m_High);
        }
    }
}

template <class OnExpr, class OnStmt, class OnType>
void walk_reach_expr_impl(const Expr& e, OnExpr&& on_expr, OnStmt&& on_stmt, OnType&& on_type) {
    on_expr(e);
    visit_type(on_type, e.m_Type, e.m_Span);
    if (e.m_CastType.Present()) {
        visit_type(on_type, e.m_CastType.Get(), e.m_Span);
    }
    if (e.m_BoundArguments) {
        for (const auto& arg : *e.m_BoundArguments) {
            visit_type(on_type, arg, e.m_Span);
        }
    }
    if (e.m_Count) {
        walk_reach_expr_impl(*e.m_Count, on_expr, on_stmt, on_type);
    }
    for (const auto& a : e.m_Args) {
        if (a) {
            walk_reach_expr_impl(*a, on_expr, on_stmt, on_type);
        }
    }
    for (const auto& arm : e.m_Arms) {
        if (!arm) {
            continue;
        }
        for (const auto& t : arm->m_Types) {
            visit_type(on_type, t, arm->m_Span);
        }
        for (const auto& ft : arm->m_FieldTests) {
            visit_type(on_type, ft.m_Type, arm->m_Span);
        }
        for (const auto& dp : arm->m_DropPaths) {
            visit_type(on_type, dp.second, arm->m_Span);
        }
        if (arm->m_Pattern) {
            walk_pattern_impl(
                *arm->m_Pattern,
                [&](const Expr& ex) { walk_reach_expr_impl(ex, on_expr, on_stmt, on_type); },
                on_type);
        }
        for (const auto& pp : arm->m_PayloadPatterns) {
            if (pp) {
                walk_pattern_impl(
                    *pp,
                    [&](const Expr& ex) { walk_reach_expr_impl(ex, on_expr, on_stmt, on_type); },
                    on_type);
            }
        }
        for (const auto& v : arm->m_Values) {
            if (v.m_Low) {
                walk_reach_expr_impl(*v.m_Low, on_expr, on_stmt, on_type);
            }
            if (v.m_High) {
                walk_reach_expr_impl(*v.m_High, on_expr, on_stmt, on_type);
            }
        }
        if (arm->m_Guard) {
            walk_reach_expr_impl(*arm->m_Guard, on_expr, on_stmt, on_type);
        }
        if (arm->m_Expr) {
            walk_reach_expr_impl(*arm->m_Expr, on_expr, on_stmt, on_type);
        }
        if (arm->m_Body) {
            on_stmt(*arm->m_Body);
        }
    }
}

template <class OnExpr, class OnType>
void walk_reach_stmt_impl(const Stmt& s, OnExpr&& on_expr, OnType&& on_type) {
    visit_type(on_type, s.m_Type, s.m_Span);
    if (s.m_Annotation) {
        visit_type(on_type, *s.m_Annotation, s.m_Span);
    }
    if (s.m_Destructure) {
        visit_type(on_type, s.m_Destructure->m_Type, s.m_Span);
    }
    if (s.m_ConstFor) {
        visit_type(on_type, s.m_ConstFor->m_TargetType, s.m_Span);
        visit_type(on_type, s.m_ConstFor->m_FieldType, s.m_Span);
        for (const auto& pt : s.m_ConstFor->m_PrefixTypes) {
            visit_type(on_type, pt, s.m_Span);
        }
    }
    for (const E* e : {&s.m_Expr, &s.m_Condition, &s.m_Place}) {
        if (*e) {
            walk_reach_expr_impl(
                **e, on_expr,
                [&](const Stmt& nested) { walk_reach_stmt_impl(nested, on_expr, on_type); },
                on_type);
        }
    }
    for (const auto& child : s.m_Statements) {
        if (child) {
            walk_reach_stmt_impl(*child, on_expr, on_type);
        }
    }
    for (const S* child : {&s.m_Body, &s.m_Otherwise, &s.m_Init, &s.m_Increment}) {
        if (*child) {
            walk_reach_stmt_impl(**child, on_expr, on_type);
        }
    }
}
} // namespace Agni::typed_walk
