#pragma once

#include "crux.hpp"

// The checker and reachability analysis both inspect checked bodies, including
// embedded types, patterns, guards and statements inside expression arms.
namespace crux::typed_walk {
template <class OnExpr, class OnType>
void walk_pattern_impl(const MatchPattern& pat, OnExpr&& on_expr, OnType&& on_type) {
    if (pat.struct_type) {
        on_type(*pat.struct_type);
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
    on_type(e.type);
    if (e.cast_type.present()) {
        on_type(e.cast_type.get());
    }
    if (e.bound_arguments) {
        for (const auto& arg : *e.bound_arguments) {
            on_type(arg);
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
            on_type(t);
        }
        for (const auto& ft : arm->field_tests) {
            on_type(ft.type);
        }
        for (const auto& dp : arm->drop_paths) {
            on_type(dp.second);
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
    on_type(s.type);
    if (s.annotation) {
        on_type(*s.annotation);
    }
    if (s.destructure) {
        on_type(s.destructure->type);
    }
    if (s.const_for) {
        on_type(s.const_for->target_type);
        on_type(s.const_for->field_type);
        for (const auto& pt : s.const_for->prefix_types) {
            on_type(pt);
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
} // namespace crux::typed_walk
