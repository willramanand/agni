// R9 step 4 (docs/history.md#async 2.1, D1057): the frontend half of the async transform.
// After the borrow check, each `async fn` body is normalised so every `await` is the whole
// initializer of its own `let $awaitN = await op;` statement (lowering emits one suspension point
// per such statement and nothing else crosses one), then the operation type's frame is laid out:
// a `$state` word plus a value field (and a drop flag when it needs cleanup) per local symbol.
#include "sema/types/FrameLayout.hpp"
#include "transform/async_transform.h"

#include "async_checks.hpp"
#include "base/cancellation.h"
#include "base/origin_work.h"
#include "borrow/check.h"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/clone.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "source/span.h"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crux {
namespace {
bool expression_awaits(const Expr& e);
bool statement_awaits(const Stmt& st) {
    for (const E* e : {&st.expr, &st.condition, &st.place}) {
        if (*e && expression_awaits(**e)) {
            return true;
        }
    }
    for (const auto& inner : st.statements) {
        if (inner && statement_awaits(*inner)) {
            return true;
        }
    }
    for (const S* inner : {&st.body, &st.otherwise, &st.init, &st.increment}) {
        if (*inner && statement_awaits(**inner)) {
            return true;
        }
    }
    return false;
}
bool arm_awaits(const MatchArm& arm) {
    return (arm.guard && expression_awaits(*arm.guard)) ||
           (arm.expr && expression_awaits(*arm.expr)) || (arm.body && statement_awaits(*arm.body));
}

// L10.8 (D6.7): `defer await expr;` (plus `defer discard await expr;`) is the only
// await-bearing `defer` form; nested `await` inside its operand or multi-stmt `defer` blocks stay
// refused.
bool is_defer_await(const Stmt& st) {
    if (st.kind != Stmt::Defer || !st.body) {
        return false;
    }
    const Stmt* inner = st.body.get();
    if ((inner->kind != Stmt::Expression && inner->kind != Stmt::Discard) || !inner->expr ||
        inner->expr->kind != Expr::Await || inner->expr->args.empty() || !inner->expr->args[0]) {
        return false;
    }
    return !expression_awaits(*inner->expr->args[0]);
}
bool expression_awaits(const Expr& e) {
    if (e.kind == Expr::Await) {
        return true;
    }
    for (const auto& a : e.args) {
        if (a && expression_awaits(*a)) {
            return true;
        }
    }
    for (const auto& arm : e.arms) {
        if (arm && arm_awaits(*arm)) {
            return true;
        }
    }
    return false;
}
// Whether evaluating `e` runs code with effects that lifting an `await` past it would reorder.
bool expression_calls(const Expr& e) {
    if (e.kind == Expr::Call || e.kind == Expr::MethodCall || e.kind == Expr::New) {
        return true;
    }
    for (const auto& a : e.args) {
        if (a && expression_calls(*a)) {
            return true;
        }
    }
    return !e.arms.empty();
}
void each_symbol(const Stmt& st, const std::function<void(int)>& visit);
void each_symbol(const Expr& e, const std::function<void(int)>& visit) {
    visit(e.symbol);
    for (const auto& a : e.args) {
        if (a) {
            each_symbol(*a, visit);
        }
    }
    for (const auto& arm : e.arms) {
        for (int s : arm->symbols) {
            visit(s);
        }
        for (const E* x : {&arm->guard, &arm->expr}) {
            if (*x) {
                each_symbol(**x, visit);
            }
        }
        if (arm->body) {
            each_symbol(*arm->body, visit);
        }
    }
}
void each_symbol(const Stmt& st, const std::function<void(int)>& visit) {
    visit(st.symbol);
    for (const E* e : {&st.expr, &st.condition, &st.place}) {
        if (*e) {
            each_symbol(**e, visit);
        }
    }
    for (const auto& inner : st.statements) {
        if (inner) {
            each_symbol(*inner, visit);
        }
    }
    for (const S* inner : {&st.body, &st.otherwise, &st.init, &st.increment}) {
        if (*inner) {
            each_symbol(**inner, visit);
        }
    }
}

std::string not_across_await_reason(const Program& program, const Type& type,
                                    std::set<const Structure*>& seen_structs,
                                    std::set<const Enumeration*>& seen_enums) {
    const auto has_attr = [](const std::vector<BuiltinAnnotation>& annotations) {
        return std::ranges::any_of(annotations, [](const BuiltinAnnotation& a) {
            return a.space == "task" && a.name == "not_across_await";
        });
    };
    if (type.form == Type::Optional || type.form == Type::Array || type.form == Type::Owner) {
        return type.element
                   ? not_across_await_reason(program, *type.element, seen_structs, seen_enums)
                   : std::string{};
    }
    if (type.form == Type::Result) {
        if (type.element) {
            if (auto r = not_across_await_reason(program, *type.element, seen_structs, seen_enums);
                !r.empty()) {
                return r;
            }
        }
        return type.error ? not_across_await_reason(program, *type.error, seen_structs, seen_enums)
                          : std::string{};
    }
    if (type.form == Type::Tuple && type.params) {
        for (const auto& elem : *type.params) {
            if (auto r = not_across_await_reason(program, elem, seen_structs, seen_enums);
                !r.empty()) {
                return r;
            }
        }
        return {};
    }
    if (type.form != Type::Named) {
        return {};
    }
    if (program.structures) {
        if (auto it = program.structures->find(type.name); it != program.structures->end()) {
            const Structure* s = it->second;
            if (has_attr(s->annotations) ||
                (s->instance_of && has_attr(s->instance_of->annotations))) {
                return display_diagnostic_type(program, type);
            }
            if (seen_structs.insert(s).second) {
                const Function* afn = s->async_fn
                                          ? s->async_fn
                                          : (s->instance_of ? s->instance_of->async_fn : nullptr);
                if (afn) {
                    for (const auto& p : afn->parameters) {
                        if (auto r =
                                not_across_await_reason(program, p.type, seen_structs, seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                    for (const auto& arg : s->instance_args) {
                        if (auto r =
                                not_across_await_reason(program, arg, seen_structs, seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                } else {
                    for (const auto& field : s->fields) {
                        if (auto r = not_across_await_reason(program, field.type, seen_structs,
                                                             seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                }
            }
            return {};
        }
    }
    if (program.enumerations) {
        if (auto it = program.enumerations->find(type.name); it != program.enumerations->end()) {
            const Enumeration* en = it->second;
            if (has_attr(en->annotations) ||
                (en->instance_of && has_attr(en->instance_of->annotations))) {
                return display_diagnostic_type(program, type);
            }
            if (seen_enums.insert(en).second) {
                for (const auto& variant : en->variants) {
                    for (const auto& field : variant.fields) {
                        if (auto r = not_across_await_reason(program, field.type, seen_structs,
                                                             seen_enums);
                            !r.empty()) {
                            return r;
                        }
                    }
                }
            }
        }
    }
    return {};
}
std::string not_across_await_type(const Program& program, const Type& type) {
    std::set<const Structure*> seen_structs;
    std::set<const Enumeration*> seen_enums;
    return not_across_await_reason(program, type, seen_structs, seen_enums);
}

class Transform {
    Program& program;
    Source& source;
    Function& f;
    int next = 0;
    size_t awaits = 0;
    size_t transform_defer_depth = 0;
    bool has_defer_await = false;
    bool has_async_let = false;
    std::unordered_map<int, const Stmt*> async_let_stmts;
    std::vector<const Stmt*> async_let_order;

    [[noreturn]] void refuse(const std::string& what, Span span) {
        source.fail("E0901",
                    what + " is not implemented yet in an `async fn`; " +
                        "bind the awaited value with `let` first",
                    span);
    }
    // `$awaitN` read back where the `await` stood (moved out when it owns a resource).
    static E read(const Stmt& binding, Span span) {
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
    void suspension(Stmt& st, std::vector<S>& before) {
        lift(st.expr->args[0], before, false);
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
    S local(const std::string& name, E value) {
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
    static bool if_awaits(const Expr& e) {
        return e.kind == Expr::Match && !e.statement_match && !e.args.empty() &&
               std::any_of(e.arms.begin(), e.arms.end(),
                           [](const auto& arm) { return arm_awaits(*arm); });
    }
    // An awaiting `if` / `match` expression `e` would lift (not inside another one's arms: those
    // lift into the arm's statements).
    static bool holds_awaiting_if(const Expr& e) {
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
    static bool inert(const Expr& e) {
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
    static bool copied_read(const Expr& e) {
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
    void if_arms(Expr& e, std::vector<S>& before) {
        lift(e.args[0], before, false);
        if (e.text != "if") {
            if (!e.args[0]->is_place && e.args[0]->type.needs_cleanup()) {
                refuse("an `await` in an arm of a `match` on a temporary that owns a resource",
                       e.span);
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
            }
            if (arm->body) {
                nested(arm->body);
            }
            if (arm->expr && expression_awaits(*arm->expr)) {
                std::vector<S> value;
                if (if_awaits(*arm->expr)) {
                    if_arms(*arm->expr, value); // `else if`: the nested value stays in place
                } else {
                    lift(arm->expr, value, false);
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
    void lift(E& e, std::vector<S>& before, bool conditional) {
        if (!e || !expression_awaits(*e)) {
            return;
        }
        if (e->kind == Expr::Await) {
            if (conditional) {
                refuse("an `await` that runs only on some paths of an expression (`&&`, `||`, "
                       "`??`)",
                       e->span);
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
            e = read(*st, span);
            before.push_back(std::move(st));
            return;
        }
        if (if_awaits(*e)) {
            if (conditional) {
                refuse("an `await` that runs only on some paths of an expression (`&&`, `||`, "
                       "`??`)",
                       e->span);
            }
            if_arms(*e, before);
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
                    }
                    auto copy = local("$arg", std::move(earlier));
                    earlier = read(*copy, copy->span);
                    before.push_back(std::move(copy));
                }
            }
            lift(a, before, conditional || (short_circuit && i > 0));
            effects = effects || expression_calls(*a);
        }
    }
    void nested(S& body) {
        if (!body) {
            return;
        }
        if (body->kind == Stmt::Block) {
            block(body->statements);
            return;
        }
        std::vector<S> before;
        statement(body, before);
        if (before.empty()) {
            return;
        }
        auto wrapped = make_stmt();
        wrapped->kind = Stmt::Block;
        wrapped->span = body->span;
        before.push_back(std::move(body));
        wrapped->statements = std::move(before);
        body = std::move(wrapped);
    }
    void statement(S& st, std::vector<S>& before) {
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
            }
            lift(st->expr, before, false);
            break;
        case Stmt::Return:
            lift(st->expr, before, false);
            break;
        case Stmt::If:
        case Stmt::IfLet:
            lift(st->condition, before, false);
            nested(st->body);
            nested(st->otherwise);
            break;
        case Stmt::While:
        case Stmt::For:
            if (st->init) {
                statement(st->init, before);
            }
            if ((st->condition && expression_awaits(*st->condition)) ||
                (st->increment && statement_awaits(*st->increment))) {
                refuse("an `await` in a loop condition or step", st->span);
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
            const auto& scrutinee = *m.args[0];
            for (auto& arm : m.arms) {
                if (arm->guard && expression_awaits(*arm->guard)) {
                    refuse("an `await` in a `match` guard", arm->guard->span);
                }
                if (arm->expr && arm->body && expression_awaits(*arm->expr)) {
                    refuse("an `await` in a `match` arm value after its statements", arm->span);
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
                }
                nested(arm->body);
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
            }
            break;
        default:
            break;
        }
    }
    void block(std::vector<S>& statements) {
        std::vector<S> out;
        out.reserve(statements.size());
        for (auto& st : statements) {
            std::vector<S> before;
            statement(st, before);
            for (auto& b : before) {
                out.push_back(std::move(b));
            }
            out.push_back(std::move(st));
        }
        statements = std::move(out);
    }

    // The frame: every symbol the poll fn binds (lowering's local_slot / statement_local).
    std::vector<std::pair<int, std::pair<std::string, Type>>> frame;
    std::set<int> seen;
    void slot(int symbol, const std::string& name, const Type& type) {
        if ((symbol >= 0 || symbol <= -2) && seen.insert(symbol).second) {
            frame.push_back({symbol, {name, type}});
        }
    }
    // A slot is observable by another thread only if the poll can return pending
    // with the slot live. Keep the first incompatible binding in each lexical
    // scope, even if its only remaining use is cleanup on cancellation.
    struct Conflict {
        std::string name;
        const Type* type;
        ThreadMarker marker;
    };
    std::optional<Conflict> conflict;
    bool transfer = false;
    bool share = false;
    struct GuardBinding {
        int symbol = -1;
        std::string name;
        Type type;
        std::string guard_type;
        size_t scope_depth = 0;
        int branch_depth = 0;
    };
    std::vector<GuardBinding> guard_bindings;
    std::map<int, size_t> guard_decl_scope;
    size_t guard_scope_depth = 0;
    int guard_branch_depth = 0;
    size_t defer_depth = 0;
    size_t next_defer = 0;
    void pop_guards(size_t depth) {
        std::erase_if(guard_bindings,
                      [depth](const GuardBinding& b) { return b.scope_depth > depth; });
    }
    void retain(const std::string& name, const Type& type, int symbol = -1) {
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
    void check_suspension_site(Span span, const Type& op_type, const std::string& label,
                               const char* construct) {
        if (!guard_bindings.empty()) {
            const auto& g = guard_bindings.front();
            std::string shown = g.name.starts_with('$') ? "temporary" : g.name;
            const std::string help_name = g.name.starts_with('$') ? "this value" : g.name;
            shown += ": " + display_diagnostic_type(program, g.type);
            source.fail(diagnostic_rules::error(
                source, diagnostic_rules::not_across_await, span,
                "`" + shown + "` cannot be held across `" + construct + "` (`" + g.guard_type +
                    "` is marked `@task::not_across_await`)",
                construct,
                "Drop or end the scope of `" + help_name + "` before the `" + construct + "`."));
        }
        if (auto guard = not_across_await_type(program, op_type); !guard.empty()) {
            const std::string shown = "temporary: " + display_diagnostic_type(program, op_type);
            source.fail(diagnostic_rules::error(
                source, diagnostic_rules::not_across_await, span,
                "`" + shown + "` cannot be held across `" + construct + "` (`" + guard +
                    "` is marked `@task::not_across_await`)",
                construct,
                std::string("Do not pass `@task::not_across_await` values into a suspended `") +
                    construct + "`."));
        }
        retain(label, op_type);
        if (conflict) {
            const auto& [name, type, marker] = *conflict;
            std::string shown = name.starts_with('$') ? "temporary" : name;
            shown += ": " + display_diagnostic_type(program, *type);
            const auto promise = marker == ThreadMarker::Transfer ? "Transfer" : "Share";
            const auto policy =
                marker == ThreadMarker::Transfer ? "@task::local" : "@task::no_share";
            source.fail("E0865",
                        "`" + shown + "` is kept across `await` in an operation that promises " +
                            promise + ". End its scope before suspension or mark the async fn `" +
                            policy + "`",
                        span);
        }
    }
    void check_child(const Expr& e) {
        check_suspension_site(e.span, e.args[0]->type, "awaited operation", "await");
    }
    void collect(const Stmt& st, bool arm_scope = false) {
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
                }
                check_suspension_site(st.span, st.type, st.name, "async let");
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
    void collect(const Expr& e) {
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

  public:
    Transform(Program& program, Source& source, Function& f)
        : program(program), source(source), f(f) {}
    void check_suspensions(OriginCounters counters) {
        int top = -1;
        const auto highest = [&](int s) { top = std::max(top, s); };
        for (const auto& p : f.parameters) {
            highest(p.symbol);
        }
        each_symbol(*f.body, highest);
        next = top + 1;
        std::vector<S> before;
        statement(f.body, before);
        if (!f.partial_moves.empty() && awaits > 0) {
            refuse("moving a field out of a local (a partial move)", f.span);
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
        // A syntactic move to the left of a nested await executes only after
        // resumption. Check the pending set on the normalized body, even for
        // operations whose only cancellation point is their unpolled state.
        if (std::ranges::any_of(frame, [](const auto& binding) {
                return binding.second.second.contains_linear();
            })) {
            check_frame_cancellation(program, source, f, counters);
        }
    }
    void run(OriginCounters counters) {
        check_suspensions(counters);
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
};
// A frame holding its own operation by value (directly or through a child's frame) has no
// finite size: a recursive `async fn` must box the recursive call.
bool holds(const Type& type, const Structure& target, std::set<const Structure*>& open,
           const Program& program) {
    if (type.form == Type::Result) {
        return holds(*type.element, target, open, program) ||
               holds(*type.error, target, open, program);
    }
    if (type.form == Type::Optional || type.form == Type::Array) {
        return holds(*type.element, target, open, program);
    }
    if (type.form != Type::Named) {
        return false;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        return false;
    }
    const auto* s = found->second;
    if (s == &target) {
        return true;
    }
    if (!open.insert(s).second) {
        return false;
    }
    for (const auto& field : s->fields) {
        if (holds(field.type, target, open, program)) {
            return true;
        }
    }
    return false;
}
} // namespace

static bool concrete_body(const Function& f) {
    return f.async_function && f.async_op && f.async_poll && f.body && f.generics.empty();
}

void check_editor_suspensions(Program& program) {
    if (program.async_polls.empty() || program.units.empty() ||
        program.units.front()->snapshot_hydrated) {
        return;
    }
    auto& root = *program.units.front();
    AstArenaPauseGuard pause;
    bool failed = false;
    for (auto& f : root.module.functions) {
        if (!concrete_body(f)) {
            continue;
        }
        if (!recover(*root.source, [&] {
                // A by-value parameter can need rollback even before the first poll.
                if (!statement_awaits(*f.body) &&
                    !std::ranges::any_of(f.parameters, [](const Parameter& p) {
                        return p.type.contains_linear();
                    })) {
                    return;
                }
                // Cancellation replay needs the checked signature and the normalized
                // body of this very function. Restore the original tree on every exit.
                struct Restore {
                    Function& function;
                    S original;
                    ~Restore() {
                        function.body = std::move(original);
                    }
                } restore{f, std::exchange(f.body, clone_editor_body(*f.body))};
                PollCancellation();
                Transform(program, *root.source, f).check_suspensions({});
            })) {
            failed = true;
        }
    }
    if (failed) {
        throw Stop{};
    }
}

[[noreturn]] static void fail_recursive_async(Source& source, const Function& f) {
    Diagnostic diagnostic{
        "E0901",
        "a recursive `async fn` ('" + f.name +
            "' awaits itself) needs explicit boxing: its frame would hold itself",
        f.span,
        source.locate(f.span),
    };
    diagnostic.related.push_back(
        {source.locate(f.span),
         "use a manual state machine (`struct` + `impl task::Operation`) with explicit "
         "heap-allocated storage (`new`) for recursive steps"});
    source.fail(std::move(diagnostic));
}

void transform_bodies(Program& program, bool root_only, OriginCounters counters) {
    std::vector<std::pair<Unit*, Function*>> done;
    const size_t limit =
        root_only ? std::min<size_t>(1, program.units.size()) : program.units.size();
    bool failed = false;
    const auto transform_one = [&](Unit& unit, Function& f) {
        if (!concrete_body(f)) {
            return; // R9 s5: a generic body transforms per instance
                    // (async_transform_instance)
        }
        if (unit.snapshot_hydrated) {
            // G5.0: std.cxmod carries the transformed body and laid-out frame (and its
            // layout); transforming again would re-lift the lifted awaits.
            if (!program.nominal_layouts->contains(f.async_op->type.name.str())) {
                MeasureAsyncFrame(program, *f.async_op, *unit.source);
            }
            return;
        }
        if (!recover(*unit.source, [&] { Transform(program, *unit.source, f).run(counters); })) {
            failed = true;
            return;
        }
        done.emplace_back(&unit, &f);
    };
    for (size_t ui = 0; ui < limit; ++ui) {
        auto& unit = program.units[ui];
        AstArenaScope arena_scope(ensure_arena(unit->module).get());
        for (auto& f : unit->module.functions) {
            transform_one(*unit, f);
        }
        for (auto& fp : unit->module.synthesized_methods) {
            if (fp) {
                transform_one(*unit, *fp);
            }
        }
    }
    if (failed) {
        throw Stop{};
    }
    for (const auto& [unit, f] : done) {
        std::set<const Structure*> open;
        open.insert(f->async_op);
        for (const auto& field : f->async_op->fields) {
            if (holds(field.type, *f->async_op, open, program)) {
                fail_recursive_async(*unit->source, *f);
            }
        }
    }
    std::vector<const Structure*> frames;
    frames.reserve(done.size());
    for (const auto& [unit, f] : done) {
        frames.push_back(f->async_op);
    }
    RemeasureAsyncFrames(program, frames);
}
void async_transform(Program& program, bool root_only, OriginCounters counters) {
    if (root_only || program.units.empty()) {
        transform_bodies(program, root_only, counters);
        return;
    }
    with_merged_diagnostics(*program.units.front()->source, program.units,
                            [&] { transform_bodies(program, false, counters); });
}
void async_transform_instance(Program& program, Source& source, Function& f,
                              OriginCounters counters) {
    Transform(program, source, f).run(counters);
    std::set<const Structure*> open;
    open.insert(f.async_op);
    for (const auto& field : f.async_op->fields) {
        if (holds(field.type, *f.async_op, open, program)) {
            fail_recursive_async(source, f);
        }
    }
}
} // namespace crux
