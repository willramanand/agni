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
    if (pat.struct_type) {
        visit_type(on_type, *pat.struct_type, pat.span);
    }
    for (const auto& entry : pat.entries) {
        if (entry.sub) {
            walk_pattern_impl(*entry.sub, on_expr, on_type);
        }
    }
    for (const auto& v : pat.values) {
        if (v.low) {
            on_expr(*v.low);
        }
        if (v.high) {
            on_expr(*v.high);
        }
    }
}

template <class OnExpr, class OnStmt, class OnType>
void walk_reach_expr_impl(const Expr& e, OnExpr&& on_expr, OnStmt&& on_stmt, OnType&& on_type) {
    on_expr(e);
    visit_type(on_type, e.type, e.span);
    if (e.cast_type.present()) {
        visit_type(on_type, e.cast_type.get(), e.span);
    }
    if (e.bound_arguments) {
        for (const auto& arg : *e.bound_arguments) {
            visit_type(on_type, arg, e.span);
        }
    }
    if (e.count) {
        walk_reach_expr_impl(*e.count, on_expr, on_stmt, on_type);
    }
    for (const auto& a : e.args) {
        if (a) {
            walk_reach_expr_impl(*a, on_expr, on_stmt, on_type);
        }
    }
    for (const auto& arm : e.arms) {
        if (!arm) {
            continue;
        }
        for (const auto& t : arm->types) {
            visit_type(on_type, t, arm->span);
        }
        for (const auto& ft : arm->field_tests) {
            visit_type(on_type, ft.type, arm->span);
        }
        for (const auto& dp : arm->drop_paths) {
            visit_type(on_type, dp.second, arm->span);
        }
        if (arm->pattern) {
            walk_pattern_impl(
                *arm->pattern,
                [&](const Expr& ex) { walk_reach_expr_impl(ex, on_expr, on_stmt, on_type); },
                on_type);
        }
        for (const auto& pp : arm->payload_patterns) {
            if (pp) {
                walk_pattern_impl(
                    *pp,
                    [&](const Expr& ex) { walk_reach_expr_impl(ex, on_expr, on_stmt, on_type); },
                    on_type);
            }
        }
        for (const auto& v : arm->values) {
            if (v.low) {
                walk_reach_expr_impl(*v.low, on_expr, on_stmt, on_type);
            }
            if (v.high) {
                walk_reach_expr_impl(*v.high, on_expr, on_stmt, on_type);
            }
        }
        if (arm->guard) {
            walk_reach_expr_impl(*arm->guard, on_expr, on_stmt, on_type);
        }
        if (arm->expr) {
            walk_reach_expr_impl(*arm->expr, on_expr, on_stmt, on_type);
        }
        if (arm->body) {
            on_stmt(*arm->body);
        }
    }
}

template <class OnExpr, class OnType>
void walk_reach_stmt_impl(const Stmt& s, OnExpr&& on_expr, OnType&& on_type) {
    visit_type(on_type, s.type, s.span);
    if (s.annotation) {
        visit_type(on_type, *s.annotation, s.span);
    }
    if (s.destructure) {
        visit_type(on_type, s.destructure->type, s.span);
    }
    if (s.const_for) {
        visit_type(on_type, s.const_for->target_type, s.span);
        visit_type(on_type, s.const_for->field_type, s.span);
        for (const auto& pt : s.const_for->prefix_types) {
            visit_type(on_type, pt, s.span);
        }
    }
    for (const E* e : {&s.expr, &s.condition, &s.place}) {
        if (*e) {
            walk_reach_expr_impl(
                **e, on_expr,
                [&](const Stmt& nested) { walk_reach_stmt_impl(nested, on_expr, on_type); },
                on_type);
        }
    }
    for (const auto& child : s.statements) {
        if (child) {
            walk_reach_stmt_impl(*child, on_expr, on_type);
        }
    }
    for (const S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
        if (*child) {
            walk_reach_stmt_impl(**child, on_expr, on_type);
        }
    }
}
} // namespace Agni::typed_walk
