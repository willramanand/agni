#include "sema/async/AsyncInternal.hpp"

#include "async_checks.hpp"
#include "base/OriginWork.hpp"
#include "borrow/Check.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/check_program.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Agni::async_internal {

void Transform::record_stop(Diagnostic&& diagnostic) {
    RecordFailure(source, std::move(diagnostic));
    bail_ = BailKind::kStop;
}
void Transform::fail_nonthrowing(std::string code, std::string message, Span span) {
    record_stop(Diagnostic{std::move(code), std::move(message), span, source.Locate(span)});
}
void Transform::slot(int symbol, const std::string& name, const Type& type) {
    if ((symbol >= 0 || symbol <= -2) && seen.insert(symbol).second) {
        frame.push_back({symbol, {name, type}});
    }
}
void Transform::pop_guards(size_t depth) {
    std::erase_if(guard_bindings,
                  [depth](const GuardBinding& b) { return b.scope_depth > depth; });
}
void Transform::retain(const std::string& name, const Type& type, int symbol) {
    if (auto guard = not_across_await_type(program, type); !guard.empty()) {
        if (symbol >= 0) {
            guard_decl_scope.try_emplace(symbol, guard_scope_depth);
            const size_t scope = guard_decl_scope[symbol];
            guard_bindings.push_back(
                {symbol, name, type, std::move(guard), scope, guard_branch_depth});
        }
        return;
    }
    if (conflict) {
        return;
    }
    if (transfer && !thread_marker(program, type, ThreadMarker::Transfer)) {
        conflict = Conflict{name, &type, ThreadMarker::Transfer};
    } else if (share && !thread_marker(program, type, ThreadMarker::Share)) {
        conflict = Conflict{name, &type, ThreadMarker::Share};
    }
}
void Transform::check_suspension_site(Span span, const Type& op_type, const std::string& label,
                           const char* construct) {
    if (aborted()) {
        return;
    }
    if (!guard_bindings.empty()) {
        const auto& g = guard_bindings.front();
        std::string shown = g.name.starts_with('$') ? "temporary" : g.name;
        const std::string help_name = g.name.starts_with('$') ? "this value" : g.name;
        shown += ": " + display_diagnostic_type(program, g.type);
        record_stop(diagnostic_rules::error(
            source, diagnostic_rules::not_across_await, span,
            "`" + shown + "` cannot be held across `" + construct + "` (`" + g.guard_type +
                "` is marked `@task::not_across_await`)",
            construct,
            "Drop or end the scope of `" + help_name + "` before the `" + construct + "`."));
        return;
    }
    if (auto guard = not_across_await_type(program, op_type); !guard.empty()) {
        const std::string shown = "temporary: " + display_diagnostic_type(program, op_type);
        record_stop(diagnostic_rules::error(
            source, diagnostic_rules::not_across_await, span,
            "`" + shown + "` cannot be held across `" + construct + "` (`" + guard +
                "` is marked `@task::not_across_await`)",
            construct,
            std::string("Do not pass `@task::not_across_await` values into a suspended `") +
                construct + "`."));
        return;
    }
    retain(label, op_type);
    if (conflict) {
        const auto& [name, type, marker] = *conflict;
        std::string shown = name.starts_with('$') ? "temporary" : name;
        shown += ": " + display_diagnostic_type(program, *type);
        const auto promise = marker == ThreadMarker::Transfer ? "Transfer" : "Share";
        const auto policy =
            marker == ThreadMarker::Transfer ? "@task::local" : "@task::no_share";
        fail_nonthrowing("E0865",
                         "`" + shown + "` is kept across `await` in an operation that promises " +
                             promise + ". End its scope before suspension or mark the async fn `" +
                             policy + "`",
                         span);
        return;
    }
}
void Transform::check_child(const Expr& e) {
    check_suspension_site(e.span, e.args[0]->type, "awaited operation", "await");
}
void Transform::collect(const Stmt& st, bool arm_scope) {
    if (aborted()) {
        return;
    }
    const auto outer = conflict;
    const size_t outer_scope = guard_scope_depth;
    const int outer_branch = guard_branch_depth;
    if (!arm_scope && st.kind != Stmt::Binding) {
        ++guard_scope_depth;
    }
    if ((st.kind == Stmt::Binding || st.kind == Stmt::IfLet) && st.symbol >= 0) {
        slot(st.symbol, st.name, st.type);
    }
    if (st.kind == Stmt::IfLet) {
        if (st.condition) {
            collect(*st.condition);
        }
        ++guard_branch_depth;
        ++guard_scope_depth;
        if (st.symbol >= 0) {
            retain(st.name, st.type, st.symbol);
        }
        if (st.body) {
            collect(*st.body);
        }
        conflict = outer;
        pop_guards(outer_scope + 1);
        guard_scope_depth = outer_scope + 1;
        if (st.otherwise) {
            collect(*st.otherwise);
        }
        pop_guards(outer_scope);
        guard_scope_depth = outer_scope;
        guard_branch_depth = outer_branch;
        return;
    }
    if (st.kind == Stmt::Binding) {
        if (st.async_let) {
            if (st.expr) {
                collect(*st.expr);
                if (aborted()) {
                    return;
                }
            }
            check_suspension_site(st.span, st.type, st.name, "async let");
            if (aborted()) {
                return;
            }
            if (st.symbol >= 0) {
                async_let_stmts.emplace(st.symbol, &st);
                async_let_order.push_back(&st);
                retain(st.name, st.type, st.symbol);
            }
            return;
        }
        for (const E* e : {&st.expr, &st.condition, &st.place}) {
            if (*e) {
                collect(**e);
            }
        }
        if (st.symbol >= 0) {
            retain(st.name, st.type, st.symbol);
        }
        return;
    }
    if (st.kind == Stmt::If || st.kind == Stmt::While || st.kind == Stmt::For) {
        if (st.init) {
            collect(*st.init);
        }
        if (st.kind == Stmt::If && st.condition) {
            collect(*st.condition);
        }
        ++guard_branch_depth;
        if (st.kind != Stmt::If) {
            for (const E* e : {&st.expr, &st.condition, &st.place}) {
                if (*e) {
                    collect(**e);
                }
            }
        }
        if (st.body) {
            collect(*st.body);
        }
        if (st.otherwise) {
            conflict = outer;
            pop_guards(outer_scope + 1);
            collect(*st.otherwise);
        }
        if (st.increment) {
            collect(*st.increment);
        }
        conflict = outer;
        pop_guards(outer_scope);
        guard_scope_depth = outer_scope;
        guard_branch_depth = outer_branch;
        return;
    }
    if (st.kind == Stmt::Assign) {
        for (const E* e : {&st.expr, &st.place}) {
            if (*e) {
                collect(**e);
            }
        }
        const Expr* root = st.place.get();
        while (root && (root->kind == Expr::Member || root->kind == Expr::Index) &&
               !root->args.empty() && root->args[0] && !root->args[0]->type.reference()) {
            root = root->args[0].get();
        }
        if (root && root->kind == Expr::Name && root->symbol >= 0 &&
            !not_across_await_type(program, root->type).empty()) {
            const bool active = std::ranges::any_of(guard_bindings, [&](const GuardBinding& b) {
                return b.symbol == root->symbol;
            });
            if (!active) {
                const std::string vname =
                    root->text.empty() ? std::string("value") : root->text;
                retain(vname, root->type, root->symbol);
            }
        }
        conflict = outer;
        pop_guards(outer_scope);
        guard_scope_depth = outer_scope;
        return;
    }
    if (st.kind == Stmt::Defer) {
        if (defer_depth == 0) {
            slot(-2 - static_cast<int>(next_defer++), "$defer", Type{"u8"});
        }
        if (st.body) {
            ++defer_depth;
            collect(*st.body);
            --defer_depth;
        }
        if (!arm_scope) {
            conflict = outer;
            pop_guards(outer_scope);
            guard_scope_depth = outer_scope;
        }
        return;
    }
    for (const E* e : {&st.expr, &st.condition, &st.place}) {
        if (*e) {
            collect(**e);
        }
    }
    for (const auto& inner : st.statements) {
        if (inner) {
            collect(*inner);
        }
    }
    for (const S* branch : {&st.init, &st.body, &st.otherwise, &st.increment}) {
        if (*branch) {
            collect(**branch);
        }
    }
    if (!arm_scope) {
        conflict = outer;
        pop_guards(outer_scope);
        guard_scope_depth = outer_scope;
    }
}
void Transform::collect(const Expr& e) {
    if (aborted()) {
        return;
    }
    if (e.kind == Expr::Binary && (e.text == "&&" || e.text == "||" || e.text == "??") &&
        e.args.size() == 2) {
        if (e.args[0]) {
            collect(*e.args[0]);
        }
        if (e.args[1]) {
            const int outer_branch = guard_branch_depth;
            ++guard_branch_depth;
            collect(*e.args[1]);
            guard_branch_depth = outer_branch;
        }
    } else {
        for (const auto& a : e.args) {
            if (a) {
                collect(*a);
            }
        }
    }
    if (e.kind == Expr::Move && !e.args.empty() && e.args[0] && e.args[0]->kind == Expr::Name &&
        e.args[0]->symbol >= 0) {
        const int moved_sym = e.args[0]->symbol;
        std::erase_if(guard_bindings, [&](const GuardBinding& b) {
            return b.symbol == moved_sym && b.branch_depth == guard_branch_depth;
        });
    }
    // A checker temporary dies with its statement, which never spans a suspension.
    if (e.kind == Expr::Await) {
        check_child(e);
        if (aborted()) {
            return;
        }
    }
    const bool is_async_let_await =
        e.kind == Expr::Await && !e.args.empty() && e.args[0] &&
        ((e.args[0]->kind == Expr::Move && !e.args[0]->args.empty() && e.args[0]->args[0] &&
          e.args[0]->args[0]->kind == Expr::Name &&
          async_let_stmts.contains(e.args[0]->args[0]->symbol)) ||
         (e.args[0]->kind == Expr::Name && async_let_stmts.contains(e.args[0]->symbol)));
    if (e.kind == Expr::Await && !e.args[0]->is_place && !is_async_let_await) {
        slot(e.symbol, "$awaiting", e.args[0]->type);
    }
    for (const auto& arm : e.arms) {
        const auto outer = conflict;
        const size_t outer_scope = guard_scope_depth;
        const int outer_branch = guard_branch_depth;
        ++guard_scope_depth;
        ++guard_branch_depth;
        for (size_t i = 0; i < arm->symbols.size() && i < arm->types.size(); ++i) {
            const std::string arm_name = i < arm->bindings.size() ? arm->bindings[i] : "$arm";
            slot(arm->symbols[i], arm_name, arm->types[i]);
            if (arm->symbols[i] >= 0) {
                retain(arm_name, arm->types[i], arm->symbols[i]);
            }
        }
        if (arm->guard) {
            collect(*arm->guard);
        }
        if (arm->body) {
            // In an expression arm the final value remains in the scope of the arm's
            // statements, including an `if` value that can itself suspend.
            collect(*arm->body, true);
        }
        if (arm->expr) {
            collect(*arm->expr);
        }
        conflict = outer;
        pop_guards(outer_scope);
        guard_scope_depth = outer_scope;
        guard_branch_depth = outer_branch;
    }
}
void Transform::check_suspensions(OriginCounters counters) {
    int top = -1;
    const auto highest = [&](int s) { top = std::max(top, s); };
    for (const auto& p : f.parameters) {
        highest(p.symbol);
    }
    each_symbol(*f.body, highest);
    next = top + 1;
    std::vector<S> before;
    statement(f.body, before);
    if (aborted()) {
        return;
    }
    if (!f.partial_moves.empty() && awaits > 0) {
        refuse("moving a field out of a local (a partial move)", f.span);
        return;
    }
    if (awaits) {
        transfer = thread_marker(program, f.async_op->type, ThreadMarker::Transfer);
        share = thread_marker(program, f.async_op->type, ThreadMarker::Share);
    }
    for (const auto& p : f.parameters) {
        slot(p.symbol, p.name, p.type);
        if (p.symbol >= 0) {
            retain(p.name, p.type, p.symbol);
        }
    }
    collect(*f.body);
    if (aborted()) {
        return;
    }
    // A syntactic move to the left of a nested await executes only after
    // resumption. Check the pending set on the normalized body, even for
    // operations whose only cancellation point is their unpolled state.
    if (std::ranges::any_of(frame, [](const auto& binding) {
            return binding.second.second.contains_linear();
        })) {
        check_frame_cancellation(program, source, f, counters);
    }
}
void Transform::run(OriginCounters counters) {
    check_suspensions(counters);
    if (aborted()) {
        return;
    }
    auto& op = *f.async_op;
    op.async_states = awaits;
    op.fields.clear();
    op.async_slots.clear();
    op.fields.reserve(frame.size() * 2 + 1);
    op.async_slots.reserve(frame.size());
    const auto field = [&](const std::string& name, const Type& type) {
        Field made;
        made.name = name;
        made.type = type;
        made.span = f.span;
        op.fields.push_back(std::move(made));
        return op.fields.size() - 1;
    };
    field("$state", Type{"u32"});
    for (const auto& [symbol, named] : frame) {
        const auto& [name, type] = named;
        Structure::AsyncSlot entry;
        entry.symbol = symbol;
        if (symbol <= -2) {
            entry.flag = field("$defer" + std::to_string(-2 - symbol), Type{"bool"});
            entry.value = entry.flag;
        } else {
            const bool empty = type.form == Type::Named && type.name == "void";
            entry.value = field(name + "$" + std::to_string(symbol), empty ? Type{"u8"} : type);
            if (type.needs_cleanup()) {
                entry.flag = field("$live" + std::to_string(symbol), Type{"bool"});
            }
        }
        op.async_slots.push_back(entry);
    }
    if (has_defer_await || has_async_let) {
        Structure::AsyncSlot cont;
        cont.symbol = -1;
        cont.value = field("$defer_cont", Type{"u32"});
        cont.flag = SIZE_MAX;
        op.async_slots.push_back(cont);
    }
    if ((has_defer_await || has_async_let) &&
        !(f.result.form == Type::Named && f.result.name == "void")) {
        Structure::AsyncSlot res;
        res.symbol = -1;
        res.value = field("$result", f.result);
        if (f.result.needs_cleanup()) {
            res.flag = field("$result_live", Type{"bool"});
        }
        op.async_slots.push_back(res);
    }
    for (const Stmt* al : async_let_order) {
        Structure::AsyncSlot state_slot;
        state_slot.symbol = -1;
        state_slot.value = field("$al_state$" + std::to_string(al->symbol), Type{"u8"});
        state_slot.flag = SIZE_MAX;
        op.async_slots.push_back(state_slot);
        if (al->condition &&
            !(al->condition->type.form == Type::Named && al->condition->type.name == "void")) {
            Structure::AsyncSlot res_slot;
            res_slot.symbol = -1;
            res_slot.value =
                field("$al_res$" + std::to_string(al->symbol), al->condition->type);
            if (al->condition->type.needs_cleanup()) {
                res_slot.flag =
                    field("$al_res_live$" + std::to_string(al->symbol), Type{"bool"});
            }
            op.async_slots.push_back(res_slot);
        }
    }
    auto& poll = *f.async_poll;
    for (auto& parameter : poll.parameters) { // poll(self, cx); a gen fn's next(self)
        parameter.symbol = next++;
    }
}

}  // namespace Agni::async_internal
