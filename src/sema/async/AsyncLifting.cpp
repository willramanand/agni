#include "sema/async/AsyncInternal.hpp"

#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace Agni::async_internal {

void Transform::refuse(const std::string& what, Span span) {
    fail_nonthrowing("E0901",
                     what + " is not implemented yet in an `async fn`; " +
                         "bind the awaited value with `let` first",
                     span);
}
// `$awaitN` read back where the `await` stood (moved out when it owns a resource).
E Transform::read(const Stmt& binding, Span span) {
    auto name = MakeExpr();
    name->m_Kind = Expr::Kind::Name;
    name->m_Text = binding.m_Name;
    name->m_Symbol = binding.m_Symbol;
    name->m_Type = binding.m_Type;
    name->m_Span = span;
    name->m_IsPlace = true;
    if (!binding.m_Type.NeedsCleanup() && !binding.m_Type.ContainsLinear()) {
        return name;
    }
    auto moved = MakeExpr();
    moved->m_Kind = Expr::Kind::Move;
    moved->m_Type = binding.m_Type;
    moved->m_Span = span;
    moved->m_Args.push_back(std::move(name));
    return moved;
}
// Turns `st` (a Binding or an expression statement whose whole expression is `await op`)
// into the suspension statement `let <name> = await op;`.
void Transform::suspension(Stmt& st, std::vector<S>& before) {
    lift(st.m_Expr->m_Args[0], before, false);
    if (aborted()) {
        return;
    }
    if (st.m_Kind != Stmt::Kind::Binding) {
        st.m_Kind = Stmt::Kind::Binding;
        st.m_Name = "$await" + std::to_string(awaits);
        st.m_Type = st.m_Expr->m_Type;
        st.m_Symbol = next++;
        st.m_MutableBinding = false;
    }
    st.m_Expr->m_Symbol = next++;
    ++awaits;
}
// A fresh local `let <name> = value;` (lowering gives it a frame slot like any binding).
S Transform::local(const std::string& name, E value) {
    auto st = MakeStmt();
    st->m_Kind = Stmt::Kind::Binding;
    st->m_Span = value->m_Span;
    st->m_Name = name + std::to_string(next);
    st->m_Type = value->m_Type;
    st->m_Symbol = next++;
    st->m_Expr = std::move(value);
    return st;
}
// D1118: an `if c { .. } else { .. }` expression (text "if", a bool value match) whose arms
// await; D1124: also an `if let PATTERN = v` or value `match` expression.
bool Transform::if_awaits(const Expr& e) {
    return e.m_Kind == Expr::Kind::Match && !e.m_StatementMatch && !e.m_Args.empty() &&
           std::any_of(e.m_Arms.begin(), e.m_Arms.end(),
                       [](const auto& arm) { return arm_awaits(*arm); });
}
// An awaiting `if` / `match` expression `e` would lift (not inside another one's arms: those
// lift into the arm's statements).
bool Transform::holds_awaiting_if(const Expr& e) {
    if (if_awaits(e)) {
        return true;
    }
    return e.m_Kind != Expr::Kind::Match &&
           std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [](const auto& a) { return a && holds_awaiting_if(*a); });
}
// Review 1 (D1118 / D1124): an operand evaluated before a lifted awaiting `if` / `match`
// stays in place, so it runs after the arms; it is unaffected when no arm can change it:
// constants, reads of immutable locals (fresh `$await` / `$if` slots included) and their
// fields (not through `&mut` or a raw pointer).
bool Transform::inert(const Expr& e) {
    switch (e.m_Kind) {
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Null:
        return true;
    case Expr::Kind::Name:
        return !e.m_IsPlace || !e.m_MutablePlace;
    case Expr::Kind::Move:
        return !e.m_Args.empty() && e.m_Args[0]->m_Kind == Expr::Kind::Name && inert(*e.m_Args[0]);
    case Expr::Kind::Member:
        return !e.m_Args.empty() && e.m_Args[0]->m_Type.m_Form != Type::Form::MutableReference &&
               !e.m_Args[0]->m_Type.Pointer() && inert(*e.m_Args[0]);
    default:
        return static_cast<bool>(e.m_Constant);
    }
}
// A copyable operand evaluated before the lifted `if` (`x`, `x + s.v`; no call runs there:
// an await after a call is refused first) is evaluated into a fresh slot first (`let $argN
// = x;`), so it keeps its place in the evaluation order.
bool Transform::copied_read(const Expr& e) {
    return e.m_Type.Copyable() && !e.m_Type.NeedsCleanup() && e.m_Kind != Expr::Kind::Move &&
           !expression_awaits(e);
}
// D1118: makes each arm of the awaiting `if` expression `e` suspend in its own statements.
// The condition is bound first (`let $ifN = c;`), so no temporary of the statement is in
// flight when an arm suspends; an arm's value that awaits is lifted into the arm's
// statements (`{ ..; let $awaitN = await op; $awaitN }`), and an `else if` nests the same
// way. Lowering takes the arm statements in the arm's scope (arm_statements), so each
// suspension is an ordinary suspension statement.
// D1124: an `if let PATTERN = v` / `match` scrutinee stays in place (its arms bind into it,
// as for a `match` statement); a temporary one that owns a resource is refused like there.
void Transform::if_arms(Expr& e, std::vector<S>& before) {
    if (aborted()) {
        return;
    }
    lift(e.m_Args[0], before, false);
    if (aborted()) {
        return;
    }
    if (e.m_Text != "if") {
        if (!e.m_Args[0]->m_IsPlace && e.m_Args[0]->m_Type.NeedsCleanup()) {
            refuse("an `await` in an arm of a `match` on a temporary that owns a resource",
                   e.m_Span);
            return;
        }
    } else if (e.m_Args[0]->m_Kind != Expr::Kind::Name && e.m_Args[0]->m_Kind != Expr::Kind::Boolean) {
        auto condition = local("$if", std::move(e.m_Args[0]));
        e.m_Args[0] = read(*condition, condition->m_Span);
        before.push_back(std::move(condition));
    }
    for (auto& arm : e.m_Arms) {
        if (!arm_awaits(*arm)) {
            continue;
        }
        if (arm->m_Guard && expression_awaits(*arm->m_Guard)) {
            refuse("an `await` in a match guard", arm->m_Guard->m_Span);
            return;
        }
        if (arm->m_Body) {
            nested(arm->m_Body);
            if (aborted()) {
                return;
            }
        }
        if (arm->m_Expr && expression_awaits(*arm->m_Expr)) {
            std::vector<S> value;
            if (if_awaits(*arm->m_Expr)) {
                if_arms(*arm->m_Expr, value); // `else if`: the nested value stays in place
            } else {
                lift(arm->m_Expr, value, false);
            }
            if (aborted()) {
                return;
            }
            if (!arm->m_Body) {
                arm->m_Body = MakeStmt();
                arm->m_Body->m_Kind = Stmt::Kind::Block;
                arm->m_Body->m_Span = arm->m_Expr->m_Span;
            }
            for (auto& part : value) {
                arm->m_Body->m_Statements.push_back(std::move(part));
            }
        }
    }
}
void Transform::lift(E& e, std::vector<S>& before, bool conditional) {
    if (aborted() || !e || !expression_awaits(*e)) {
        return;
    }
    if (e->m_Kind == Expr::Kind::Await) {
        if (conditional) {
            refuse("an `await` that runs only on some paths of an expression (`&&`, `||`, "
                   "`??`)",
                   e->m_Span);
            return;
        }
        const Span span = e->m_Span;
        auto st = MakeStmt();
        st->m_Kind = Stmt::Kind::Binding;
        st->m_Span = span;
        st->m_Name = "$await" + std::to_string(awaits);
        st->m_Type = e->m_Type;
        st->m_Symbol = next++;
        st->m_Expr = std::move(e);
        suspension(*st, before);
        if (aborted()) {
            return;
        }
        e = read(*st, span);
        before.push_back(std::move(st));
        return;
    }
    if (if_awaits(*e)) {
        if (conditional) {
            refuse("an `await` that runs only on some paths of an expression (`&&`, `||`, "
                   "`??`)",
                   e->m_Span);
            return;
        }
        if_arms(*e, before);
        if (aborted()) {
            return;
        }
        // The value waits in its own slot, so what the statement evaluates around the `if`
        // (`x + if c { await a } else { b }`) runs after the arms, like a lifted `await`.
        auto st = local("$if", std::move(e));
        e = read(*st, st->m_Span);
        before.push_back(std::move(st));
        return;
    }
    const bool short_circuit =
        e->m_Kind == Expr::Kind::Binary && (e->m_Text == "&&" || e->m_Text == "||" || e->m_Text == "??");
    bool effects = false;
    for (size_t i = 0; i < e->m_Args.size(); ++i) {
        auto& a = e->m_Args[i];
        if (!a) {
            continue;
        }
        if (effects && expression_awaits(*a)) {
            refuse("an `await` after a call in the same expression", a->m_Span);
            return;
        }
        if (holds_awaiting_if(*a)) {
            // operands_first (`a.f(b)` taking b first): args[1..] run before args[0].
            const bool first = e->m_OperandsFirst && e->m_Args.size() > 1;
            for (size_t j = 0; j < e->m_Args.size(); ++j) {
                const bool before_a = first ? (i == 0 ? j > 0 : j > 0 && j < i) : j < i;
                auto& earlier = e->m_Args[j];
                if (!before_a || !earlier || inert(*earlier)) {
                    continue;
                }
                if (!copied_read(*earlier)) {
                    refuse("an `if` / `match` expression whose arms await, after an operand "
                           "of the same expression its arms may change",
                           a->m_Span);
                    return;
                }
                auto copy = local("$arg", std::move(earlier));
                earlier = read(*copy, copy->m_Span);
                before.push_back(std::move(copy));
            }
        }
        lift(a, before, conditional || (short_circuit && i > 0));
        if (aborted()) {
            return;
        }
        effects = effects || expression_calls(*a);
    }
}
void Transform::nested(S& body) {
    if (aborted() || !body) {
        return;
    }
    if (body->m_Kind == Stmt::Kind::Block) {
        block(body->m_Statements);
        return;
    }
    std::vector<S> before;
    statement(body, before);
    if (aborted() || before.empty()) {
        return;
    }
    auto wrapped = MakeStmt();
    wrapped->m_Kind = Stmt::Kind::Block;
    wrapped->m_Span = body->m_Span;
    before.push_back(std::move(body));
    wrapped->m_Statements = std::move(before);
    body = std::move(wrapped);
}
void Transform::statement(S& st, std::vector<S>& before) {
    if (aborted()) {
        return;
    }
    switch (st->m_Kind) {
    case Stmt::Kind::Block:
        block(st->m_Statements);
        break;
    case Stmt::Kind::Binding:
    case Stmt::Kind::Expression:
    case Stmt::Kind::Discard:
        if (st->m_Kind == Stmt::Kind::Binding && st->m_AsyncLet) {
            has_async_let = true;
            ++awaits;
            lift(st->m_Expr, before, false);
        } else if (st->m_Expr && st->m_Expr->m_Kind == Expr::Kind::Await && !st->m_DestructureEnd) {
            suspension(*st, before);
        } else if (st->m_Expr && if_awaits(*st->m_Expr)) {
            if_arms(*st->m_Expr, before); // the whole value: it stays in place (D1118)
        } else {
            lift(st->m_Expr, before, false);
        }
        break;
    case Stmt::Kind::Assign:
        if (st->m_Place && expression_awaits(*st->m_Place)) {
            refuse("an `await` in an assignment's place", st->m_Place->m_Span);
            return;
        }
        lift(st->m_Expr, before, false);
        break;
    case Stmt::Kind::Return:
        lift(st->m_Expr, before, false);
        break;
    case Stmt::Kind::If:
    case Stmt::Kind::IfLet:
        lift(st->m_Condition, before, false);
        if (aborted()) {
            return;
        }
        nested(st->m_Body);
        nested(st->m_Otherwise);
        break;
    case Stmt::Kind::While:
    case Stmt::Kind::For:
        if (st->m_Init) {
            statement(st->m_Init, before);
            if (aborted()) {
                return;
            }
        }
        if ((st->m_Condition && expression_awaits(*st->m_Condition)) ||
            (st->m_Increment && statement_awaits(*st->m_Increment))) {
            refuse("an `await` in a loop condition or step", st->m_Span);
            return;
        }
        nested(st->m_Body);
        break;
    case Stmt::Kind::Match: {
        auto& m = *st->m_Expr;
        if (m.m_Kind != Expr::Kind::Match) {
            lift(st->m_Expr, before, false);
            break;
        }
        lift(m.m_Args[0], before, false);
        if (aborted()) {
            return;
        }
        const auto& scrutinee = *m.m_Args[0];
        for (auto& arm : m.m_Arms) {
            if (arm->m_Guard && expression_awaits(*arm->m_Guard)) {
                refuse("an `await` in a `match` guard", arm->m_Guard->m_Span);
                return;
            }
            if (arm->m_Expr && arm->m_Body && expression_awaits(*arm->m_Expr)) {
                refuse("an `await` in a `match` arm value after its statements", arm->m_Span);
                return;
            }
            if (arm->m_Expr && !arm->m_Body && expression_awaits(*arm->m_Expr)) {
                // D1124: `p => await op,` runs as the block arm `p => { discard await op; }`.
                auto value = MakeStmt();
                const auto& type = arm->m_Expr->m_Type;
                value->m_Kind = type.m_Form == Type::Form::Named && type.m_Name == "void" ? Stmt::Kind::Expression
                                                                              : Stmt::Kind::Discard;
                value->m_Span = arm->m_Expr->m_Span;
                value->m_Expr = std::move(arm->m_Expr);
                arm->m_Body = MakeStmt();
                arm->m_Body->m_Kind = Stmt::Kind::Block;
                arm->m_Body->m_Span = value->m_Span;
                arm->m_Body->m_Statements.push_back(std::move(value));
            }
            if (arm->m_Body && statement_awaits(*arm->m_Body) && !scrutinee.m_IsPlace &&
                scrutinee.m_Type.NeedsCleanup()) {
                refuse("an `await` in an arm of a `match` on a temporary that owns a resource",
                       arm->m_Span);
                return;
            }
            nested(arm->m_Body);
            if (aborted()) {
                return;
            }
        }
        break;
    }
    case Stmt::Kind::Defer:
        if (transform_defer_depth == 0 && is_defer_await(*st)) {
            ++transform_defer_depth;
            has_defer_await = true;
            std::vector<S> inner_before;
            suspension(*st->m_Body, inner_before);
            --transform_defer_depth;
            break;
        }
        if (statement_awaits(*st)) {
            refuse("an `await` in a `defer`", st->m_Span);
            return;
        }
        break;
    default:
        break;
    }
}
void Transform::block(std::vector<S>& statements) {
    std::vector<S> out;
    out.reserve(statements.size());
    for (auto& st : statements) {
        std::vector<S> before;
        statement(st, before);
        if (aborted()) {
            return;
        }
        for (auto& b : before) {
            out.push_back(std::move(b));
        }
        out.push_back(std::move(st));
    }
    statements = std::move(out);
}

}  // namespace Agni::async_internal
