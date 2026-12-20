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
    auto name = make_expr();
    name->kind = Expr::Name;
    name->text = binding.name;
    name->symbol = binding.symbol;
    name->type = binding.type;
    name->span = span;
    name->is_place = true;
    if (!binding.type.needs_cleanup() && !binding.type.contains_linear()) {
        return name;
    }
    auto moved = make_expr();
    moved->kind = Expr::Move;
    moved->type = binding.type;
    moved->span = span;
    moved->args.push_back(std::move(name));
    return moved;
}
// Turns `st` (a Binding or an expression statement whose whole expression is `await op`)
// into the suspension statement `let <name> = await op;`.
void Transform::suspension(Stmt& st, std::vector<S>& before) {
    lift(st.expr->args[0], before, false);
    if (aborted()) {
        return;
    }
    if (st.kind != Stmt::Binding) {
        st.kind = Stmt::Binding;
        st.name = "$await" + std::to_string(awaits);
        st.type = st.expr->type;
        st.symbol = next++;
        st.mutable_binding = false;
    }
    st.expr->symbol = next++;
    ++awaits;
}
// A fresh local `let <name> = value;` (lowering gives it a frame slot like any binding).
S Transform::local(const std::string& name, E value) {
    auto st = make_stmt();
    st->kind = Stmt::Binding;
    st->span = value->span;
    st->name = name + std::to_string(next);
    st->type = value->type;
    st->symbol = next++;
    st->expr = std::move(value);
    return st;
}
// D1118: an `if c { .. } else { .. }` expression (text "if", a bool value match) whose arms
// await; D1124: also an `if let PATTERN = v` or value `match` expression.
bool Transform::if_awaits(const Expr& e) {
    return e.kind == Expr::Match && !e.statement_match && !e.args.empty() &&
           std::any_of(e.arms.begin(), e.arms.end(),
                       [](const auto& arm) { return arm_awaits(*arm); });
}
// An awaiting `if` / `match` expression `e` would lift (not inside another one's arms: those
// lift into the arm's statements).
bool Transform::holds_awaiting_if(const Expr& e) {
    if (if_awaits(e)) {
        return true;
    }
    return e.kind != Expr::Match &&
           std::any_of(e.args.begin(), e.args.end(),
                       [](const auto& a) { return a && holds_awaiting_if(*a); });
}
// Review 1 (D1118 / D1124): an operand evaluated before a lifted awaiting `if` / `match`
// stays in place, so it runs after the arms; it is unaffected when no arm can change it:
// constants, reads of immutable locals (fresh `$await` / `$if` slots included) and their
// fields (not through `&mut` or a raw pointer).
bool Transform::inert(const Expr& e) {
    switch (e.kind) {
    case Expr::Integer:
    case Expr::Float:
    case Expr::Boolean:
    case Expr::Null:
        return true;
    case Expr::Name:
        return !e.is_place || !e.mutable_place;
    case Expr::Move:
        return !e.args.empty() && e.args[0]->kind == Expr::Name && inert(*e.args[0]);
    case Expr::Member:
        return !e.args.empty() && e.args[0]->type.form != Type::MutableReference &&
               !e.args[0]->type.pointer() && inert(*e.args[0]);
    default:
        return static_cast<bool>(e.constant);
    }
}
// A copyable operand evaluated before the lifted `if` (`x`, `x + s.v`; no call runs there:
// an await after a call is refused first) is evaluated into a fresh slot first (`let $argN
// = x;`), so it keeps its place in the evaluation order.
bool Transform::copied_read(const Expr& e) {
    return e.type.copyable() && !e.type.needs_cleanup() && e.kind != Expr::Move &&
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
    lift(e.args[0], before, false);
    if (aborted()) {
        return;
    }
    if (e.text != "if") {
        if (!e.args[0]->is_place && e.args[0]->type.needs_cleanup()) {
            refuse("an `await` in an arm of a `match` on a temporary that owns a resource",
                   e.span);
            return;
        }
    } else if (e.args[0]->kind != Expr::Name && e.args[0]->kind != Expr::Boolean) {
        auto condition = local("$if", std::move(e.args[0]));
        e.args[0] = read(*condition, condition->span);
        before.push_back(std::move(condition));
    }
    for (auto& arm : e.arms) {
        if (!arm_awaits(*arm)) {
            continue;
        }
        if (arm->guard && expression_awaits(*arm->guard)) {
            refuse("an `await` in a match guard", arm->guard->span);
            return;
        }
        if (arm->body) {
            nested(arm->body);
            if (aborted()) {
                return;
            }
        }
        if (arm->expr && expression_awaits(*arm->expr)) {
            std::vector<S> value;
            if (if_awaits(*arm->expr)) {
                if_arms(*arm->expr, value); // `else if`: the nested value stays in place
            } else {
                lift(arm->expr, value, false);
            }
            if (aborted()) {
                return;
            }
            if (!arm->body) {
                arm->body = make_stmt();
                arm->body->kind = Stmt::Block;
                arm->body->span = arm->expr->span;
            }
            for (auto& part : value) {
                arm->body->statements.push_back(std::move(part));
            }
        }
    }
}
void Transform::lift(E& e, std::vector<S>& before, bool conditional) {
    if (aborted() || !e || !expression_awaits(*e)) {
        return;
    }
    if (e->kind == Expr::Await) {
        if (conditional) {
            refuse("an `await` that runs only on some paths of an expression (`&&`, `||`, "
                   "`??`)",
                   e->span);
            return;
        }
        const Span span = e->span;
        auto st = make_stmt();
        st->kind = Stmt::Binding;
        st->span = span;
        st->name = "$await" + std::to_string(awaits);
        st->type = e->type;
        st->symbol = next++;
        st->expr = std::move(e);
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
                   e->span);
            return;
        }
        if_arms(*e, before);
        if (aborted()) {
            return;
        }
        // The value waits in its own slot, so what the statement evaluates around the `if`
        // (`x + if c { await a } else { b }`) runs after the arms, like a lifted `await`.
        auto st = local("$if", std::move(e));
        e = read(*st, st->span);
        before.push_back(std::move(st));
        return;
    }
    const bool short_circuit =
        e->kind == Expr::Binary && (e->text == "&&" || e->text == "||" || e->text == "??");
    bool effects = false;
    for (size_t i = 0; i < e->args.size(); ++i) {
        auto& a = e->args[i];
        if (!a) {
            continue;
        }
        if (effects && expression_awaits(*a)) {
            refuse("an `await` after a call in the same expression", a->span);
            return;
        }
        if (holds_awaiting_if(*a)) {
            // operands_first (`a.f(b)` taking b first): args[1..] run before args[0].
            const bool first = e->operands_first && e->args.size() > 1;
            for (size_t j = 0; j < e->args.size(); ++j) {
                const bool before_a = first ? (i == 0 ? j > 0 : j > 0 && j < i) : j < i;
                auto& earlier = e->args[j];
                if (!before_a || !earlier || inert(*earlier)) {
                    continue;
                }
                if (!copied_read(*earlier)) {
                    refuse("an `if` / `match` expression whose arms await, after an operand "
                           "of the same expression its arms may change",
                           a->span);
                    return;
                }
                auto copy = local("$arg", std::move(earlier));
                earlier = read(*copy, copy->span);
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
    if (body->kind == Stmt::Block) {
        block(body->statements);
        return;
    }
    std::vector<S> before;
    statement(body, before);
    if (aborted() || before.empty()) {
        return;
    }
    auto wrapped = make_stmt();
    wrapped->kind = Stmt::Block;
    wrapped->span = body->span;
    before.push_back(std::move(body));
    wrapped->statements = std::move(before);
    body = std::move(wrapped);
}
void Transform::statement(S& st, std::vector<S>& before) {
    if (aborted()) {
        return;
    }
    switch (st->kind) {
    case Stmt::Block:
        block(st->statements);
        break;
    case Stmt::Binding:
    case Stmt::Expression:
    case Stmt::Discard:
        if (st->kind == Stmt::Binding && st->async_let) {
            has_async_let = true;
            ++awaits;
            lift(st->expr, before, false);
        } else if (st->expr && st->expr->kind == Expr::Await && !st->destructure_end) {
            suspension(*st, before);
        } else if (st->expr && if_awaits(*st->expr)) {
            if_arms(*st->expr, before); // the whole value: it stays in place (D1118)
        } else {
            lift(st->expr, before, false);
        }
        break;
    case Stmt::Assign:
        if (st->place && expression_awaits(*st->place)) {
            refuse("an `await` in an assignment's place", st->place->span);
            return;
        }
        lift(st->expr, before, false);
        break;
    case Stmt::Return:
        lift(st->expr, before, false);
        break;
    case Stmt::If:
    case Stmt::IfLet:
        lift(st->condition, before, false);
        if (aborted()) {
            return;
        }
        nested(st->body);
        nested(st->otherwise);
        break;
    case Stmt::While:
    case Stmt::For:
        if (st->init) {
            statement(st->init, before);
            if (aborted()) {
                return;
            }
        }
        if ((st->condition && expression_awaits(*st->condition)) ||
            (st->increment && statement_awaits(*st->increment))) {
            refuse("an `await` in a loop condition or step", st->span);
            return;
        }
        nested(st->body);
        break;
    case Stmt::Match: {
        auto& m = *st->expr;
        if (m.kind != Expr::Match) {
            lift(st->expr, before, false);
            break;
        }
        lift(m.args[0], before, false);
        if (aborted()) {
            return;
        }
        const auto& scrutinee = *m.args[0];
        for (auto& arm : m.arms) {
            if (arm->guard && expression_awaits(*arm->guard)) {
                refuse("an `await` in a `match` guard", arm->guard->span);
                return;
            }
            if (arm->expr && arm->body && expression_awaits(*arm->expr)) {
                refuse("an `await` in a `match` arm value after its statements", arm->span);
                return;
            }
            if (arm->expr && !arm->body && expression_awaits(*arm->expr)) {
                // D1124: `p => await op,` runs as the block arm `p => { discard await op; }`.
                auto value = make_stmt();
                const auto& type = arm->expr->type;
                value->kind = type.form == Type::Named && type.name == "void" ? Stmt::Expression
                                                                              : Stmt::Discard;
                value->span = arm->expr->span;
                value->expr = std::move(arm->expr);
                arm->body = make_stmt();
                arm->body->kind = Stmt::Block;
                arm->body->span = value->span;
                arm->body->statements.push_back(std::move(value));
            }
            if (arm->body && statement_awaits(*arm->body) && !scrutinee.is_place &&
                scrutinee.type.needs_cleanup()) {
                refuse("an `await` in an arm of a `match` on a temporary that owns a resource",
                       arm->span);
                return;
            }
            nested(arm->body);
            if (aborted()) {
                return;
            }
        }
        break;
    }
    case Stmt::Defer:
        if (transform_defer_depth == 0 && is_defer_await(*st)) {
            ++transform_defer_depth;
            has_defer_await = true;
            std::vector<S> inner_before;
            suspension(*st->body, inner_before);
            --transform_defer_depth;
            break;
        }
        if (statement_awaits(*st)) {
            refuse("an `await` in a `defer`", st->span);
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
