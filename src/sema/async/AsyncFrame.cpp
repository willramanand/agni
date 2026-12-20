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
#include "sema/CheckProgram.hpp"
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
        shown += ": " + DisplayDiagnosticType(program, g.type);
        record_stop(diagnostic_rules::error(
            source, diagnostic_rules::not_across_await, span,
            "`" + shown + "` cannot be held across `" + construct + "` (`" + g.guard_type +
                "` is marked `@task::not_across_await`)",
            construct,
            "Drop or end the scope of `" + help_name + "` before the `" + construct + "`."));
        return;
    }
    if (auto guard = not_across_await_type(program, op_type); !guard.empty()) {
        const std::string shown = "temporary: " + DisplayDiagnosticType(program, op_type);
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
        shown += ": " + DisplayDiagnosticType(program, *type);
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
    check_suspension_site(e.m_Span, e.m_Args[0]->m_Type, "awaited operation", "await");
}
void Transform::collect(const Stmt& st, bool arm_scope) {
    if (aborted()) {
        return;
    }
    const auto outer = conflict;
    const size_t outer_scope = guard_scope_depth;
    const int outer_branch = guard_branch_depth;
    if (!arm_scope && st.m_Kind != Stmt::Kind::Binding) {
        ++guard_scope_depth;
    }
    if ((st.m_Kind == Stmt::Kind::Binding || st.m_Kind == Stmt::Kind::IfLet) && st.m_Symbol >= 0) {
        slot(st.m_Symbol, st.m_Name, st.m_Type);
    }
    if (st.m_Kind == Stmt::Kind::IfLet) {
        if (st.m_Condition) {
            collect(*st.m_Condition);
        }
        ++guard_branch_depth;
        ++guard_scope_depth;
        if (st.m_Symbol >= 0) {
            retain(st.m_Name, st.m_Type, st.m_Symbol);
        }
        if (st.m_Body) {
            collect(*st.m_Body);
        }
        conflict = outer;
        pop_guards(outer_scope + 1);
        guard_scope_depth = outer_scope + 1;
        if (st.m_Otherwise) {
            collect(*st.m_Otherwise);
        }
        pop_guards(outer_scope);
        guard_scope_depth = outer_scope;
        guard_branch_depth = outer_branch;
        return;
    }
    if (st.m_Kind == Stmt::Kind::Binding) {
        if (st.m_AsyncLet) {
            if (st.m_Expr) {
                collect(*st.m_Expr);
                if (aborted()) {
                    return;
                }
            }
            check_suspension_site(st.m_Span, st.m_Type, st.m_Name, "async let");
            if (aborted()) {
                return;
            }
            if (st.m_Symbol >= 0) {
                async_let_stmts.emplace(st.m_Symbol, &st);
                async_let_order.push_back(&st);
                retain(st.m_Name, st.m_Type, st.m_Symbol);
            }
            return;
        }
        for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
            if (*e) {
                collect(**e);
            }
        }
        if (st.m_Symbol >= 0) {
            retain(st.m_Name, st.m_Type, st.m_Symbol);
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::If || st.m_Kind == Stmt::Kind::While || st.m_Kind == Stmt::Kind::For) {
        if (st.m_Init) {
            collect(*st.m_Init);
        }
        if (st.m_Kind == Stmt::Kind::If && st.m_Condition) {
            collect(*st.m_Condition);
        }
        ++guard_branch_depth;
        if (st.m_Kind != Stmt::Kind::If) {
            for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
                if (*e) {
                    collect(**e);
                }
            }
        }
        if (st.m_Body) {
            collect(*st.m_Body);
        }
        if (st.m_Otherwise) {
            conflict = outer;
            pop_guards(outer_scope + 1);
            collect(*st.m_Otherwise);
        }
        if (st.m_Increment) {
            collect(*st.m_Increment);
        }
        conflict = outer;
        pop_guards(outer_scope);
        guard_scope_depth = outer_scope;
        guard_branch_depth = outer_branch;
        return;
    }
    if (st.m_Kind == Stmt::Kind::Assign) {
        for (const E* e : {&st.m_Expr, &st.m_Place}) {
            if (*e) {
                collect(**e);
            }
        }
        const Expr* root = st.m_Place.Get();
        while (root && (root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
               !root->m_Args.empty() && root->m_Args[0] && !root->m_Args[0]->m_Type.Reference()) {
            root = root->m_Args[0].Get();
        }
        if (root && root->m_Kind == Expr::Kind::Name && root->m_Symbol >= 0 &&
            !not_across_await_type(program, root->m_Type).empty()) {
            const bool active = std::ranges::any_of(guard_bindings, [&](const GuardBinding& b) {
                return b.symbol == root->m_Symbol;
            });
            if (!active) {
                const std::string vname =
                    root->m_Text.empty() ? std::string("value") : root->m_Text;
                retain(vname, root->m_Type, root->m_Symbol);
            }
        }
        conflict = outer;
        pop_guards(outer_scope);
        guard_scope_depth = outer_scope;
        return;
    }
    if (st.m_Kind == Stmt::Kind::Defer) {
        if (defer_depth == 0) {
            slot(-2 - static_cast<int>(next_defer++), "$defer", Type{"u8"});
        }
        if (st.m_Body) {
            ++defer_depth;
            collect(*st.m_Body);
            --defer_depth;
        }
        if (!arm_scope) {
            conflict = outer;
            pop_guards(outer_scope);
            guard_scope_depth = outer_scope;
        }
        return;
    }
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
        if (*e) {
            collect(**e);
        }
    }
    for (const auto& inner : st.m_Statements) {
        if (inner) {
            collect(*inner);
        }
    }
    for (const S* branch : {&st.m_Init, &st.m_Body, &st.m_Otherwise, &st.m_Increment}) {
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
    if (e.m_Kind == Expr::Kind::Binary && (e.m_Text == "&&" || e.m_Text == "||" || e.m_Text == "??") &&
        e.m_Args.size() == 2) {
        if (e.m_Args[0]) {
            collect(*e.m_Args[0]);
        }
        if (e.m_Args[1]) {
            const int outer_branch = guard_branch_depth;
            ++guard_branch_depth;
            collect(*e.m_Args[1]);
            guard_branch_depth = outer_branch;
        }
    } else {
        for (const auto& a : e.m_Args) {
            if (a) {
                collect(*a);
            }
        }
    }
    if (e.m_Kind == Expr::Kind::Move && !e.m_Args.empty() && e.m_Args[0] && e.m_Args[0]->m_Kind == Expr::Kind::Name &&
        e.m_Args[0]->m_Symbol >= 0) {
        const int moved_sym = e.m_Args[0]->m_Symbol;
        std::erase_if(guard_bindings, [&](const GuardBinding& b) {
            return b.symbol == moved_sym && b.branch_depth == guard_branch_depth;
        });
    }
    // A checker temporary dies with its statement, which never spans a suspension.
    if (e.m_Kind == Expr::Kind::Await) {
        check_child(e);
        if (aborted()) {
            return;
        }
    }
    const bool is_async_let_await =
        e.m_Kind == Expr::Kind::Await && !e.m_Args.empty() && e.m_Args[0] &&
        ((e.m_Args[0]->m_Kind == Expr::Kind::Move && !e.m_Args[0]->m_Args.empty() && e.m_Args[0]->m_Args[0] &&
          e.m_Args[0]->m_Args[0]->m_Kind == Expr::Kind::Name &&
          async_let_stmts.contains(e.m_Args[0]->m_Args[0]->m_Symbol)) ||
         (e.m_Args[0]->m_Kind == Expr::Kind::Name && async_let_stmts.contains(e.m_Args[0]->m_Symbol)));
    if (e.m_Kind == Expr::Kind::Await && !e.m_Args[0]->m_IsPlace && !is_async_let_await) {
        slot(e.m_Symbol, "$awaiting", e.m_Args[0]->m_Type);
    }
    for (const auto& arm : e.m_Arms) {
        const auto outer = conflict;
        const size_t outer_scope = guard_scope_depth;
        const int outer_branch = guard_branch_depth;
        ++guard_scope_depth;
        ++guard_branch_depth;
        for (size_t i = 0; i < arm->m_Symbols.size() && i < arm->m_Types.size(); ++i) {
            const std::string arm_name = i < arm->m_Bindings.size() ? arm->m_Bindings[i] : "$arm";
            slot(arm->m_Symbols[i], arm_name, arm->m_Types[i]);
            if (arm->m_Symbols[i] >= 0) {
                retain(arm_name, arm->m_Types[i], arm->m_Symbols[i]);
            }
        }
        if (arm->m_Guard) {
            collect(*arm->m_Guard);
        }
        if (arm->m_Body) {
            // In an expression arm the final value remains in the scope of the arm's
            // statements, including an `if` value that can itself suspend.
            collect(*arm->m_Body, true);
        }
        if (arm->m_Expr) {
            collect(*arm->m_Expr);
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
    for (const auto& p : f.m_Parameters) {
        highest(p.m_Symbol);
    }
    each_symbol(*f.m_Body, highest);
    next = top + 1;
    std::vector<S> before;
    statement(f.m_Body, before);
    if (aborted()) {
        return;
    }
    if (!f.m_PartialMoves.empty() && awaits > 0) {
        refuse("moving a field out of a local (a partial move)", f.m_Span);
        return;
    }
    if (awaits) {
        transfer = thread_marker(program, f.m_AsyncOp->m_Type, ThreadMarker::Transfer);
        share = thread_marker(program, f.m_AsyncOp->m_Type, ThreadMarker::Share);
    }
    for (const auto& p : f.m_Parameters) {
        slot(p.m_Symbol, p.m_Name, p.m_Type);
        if (p.m_Symbol >= 0) {
            retain(p.m_Name, p.m_Type, p.m_Symbol);
        }
    }
    collect(*f.m_Body);
    if (aborted()) {
        return;
    }
    // A syntactic move to the left of a nested await executes only after
    // resumption. Check the pending set on the normalized body, even for
    // operations whose only cancellation point is their unpolled state.
    if (std::ranges::any_of(frame, [](const auto& binding) {
            return binding.second.second.ContainsLinear();
        })) {
        CheckFrameCancellation(program, source, f, counters);
    }
}
void Transform::run(OriginCounters counters) {
    check_suspensions(counters);
    if (aborted()) {
        return;
    }
    auto& op = *f.m_AsyncOp;
    op.m_AsyncStates = awaits;
    op.m_Fields.clear();
    op.m_AsyncSlots.clear();
    op.m_Fields.reserve(frame.size() * 2 + 1);
    op.m_AsyncSlots.reserve(frame.size());
    const auto field = [&](const std::string& name, const Type& type) {
        Field made;
        made.m_Name = name;
        made.m_Type = type;
        made.m_Span = f.m_Span;
        op.m_Fields.push_back(std::move(made));
        return op.m_Fields.size() - 1;
    };
    field("$state", Type{"u32"});
    for (const auto& [symbol, named] : frame) {
        const auto& [name, type] = named;
        Structure::AsyncSlot entry;
        entry.m_Symbol = symbol;
        if (symbol <= -2) {
            entry.m_Flag = field("$defer" + std::to_string(-2 - symbol), Type{"bool"});
            entry.m_Value = entry.m_Flag;
        } else {
            const bool empty = type.m_Form == Type::Form::Named && type.m_Name == "void";
            entry.m_Value = field(name + "$" + std::to_string(symbol), empty ? Type{"u8"} : type);
            if (type.NeedsCleanup()) {
                entry.m_Flag = field("$live" + std::to_string(symbol), Type{"bool"});
            }
        }
        op.m_AsyncSlots.push_back(entry);
    }
    if (has_defer_await || has_async_let) {
        Structure::AsyncSlot cont;
        cont.m_Symbol = -1;
        cont.m_Value = field("$defer_cont", Type{"u32"});
        cont.m_Flag = SIZE_MAX;
        op.m_AsyncSlots.push_back(cont);
    }
    if ((has_defer_await || has_async_let) &&
        !(f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name == "void")) {
        Structure::AsyncSlot res;
        res.m_Symbol = -1;
        res.m_Value = field("$result", f.m_Result);
        if (f.m_Result.NeedsCleanup()) {
            res.m_Flag = field("$result_live", Type{"bool"});
        }
        op.m_AsyncSlots.push_back(res);
    }
    for (const Stmt* al : async_let_order) {
        Structure::AsyncSlot state_slot;
        state_slot.m_Symbol = -1;
        state_slot.m_Value = field("$al_state$" + std::to_string(al->m_Symbol), Type{"u8"});
        state_slot.m_Flag = SIZE_MAX;
        op.m_AsyncSlots.push_back(state_slot);
        if (al->m_Condition &&
            !(al->m_Condition->m_Type.m_Form == Type::Form::Named && al->m_Condition->m_Type.m_Name == "void")) {
            Structure::AsyncSlot res_slot;
            res_slot.m_Symbol = -1;
            res_slot.m_Value =
                field("$al_res$" + std::to_string(al->m_Symbol), al->m_Condition->m_Type);
            if (al->m_Condition->m_Type.NeedsCleanup()) {
                res_slot.m_Flag =
                    field("$al_res_live$" + std::to_string(al->m_Symbol), Type{"bool"});
            }
            op.m_AsyncSlots.push_back(res_slot);
        }
    }
    auto& poll = *f.m_AsyncPoll;
    for (auto& parameter : poll.m_Parameters) { // poll(self, cx); a gen fn's next(self)
        parameter.m_Symbol = next++;
    }
}

}  // namespace Agni::async_internal
