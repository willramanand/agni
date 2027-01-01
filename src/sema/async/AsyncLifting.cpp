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

namespace Agni::AsyncInternal
{
namespace
{
auto MakeTempLocal(const std::string& name, E value, int& nextSymbol, bool mutableBinding) -> S
{
    auto st = MakeStmt();
    st->m_Kind = Stmt::Kind::Binding;
    st->m_Span = value->m_Span;
    st->m_Name = name + std::to_string(nextSymbol);
    st->m_Type = value->m_Type;
    st->m_Symbol = nextSymbol++;
    st->m_Expr = std::move(value);
    st->m_MutableBinding = mutableBinding;
    return st;
}
auto PlaceName(const Stmt& binding, Span span, bool mutablePlace) -> E
{
    auto name = MakeExpr();
    name->m_Kind = Expr::Kind::Name;
    name->m_Text = binding.m_Name;
    name->m_Symbol = binding.m_Symbol;
    name->m_Type = binding.m_Type;
    name->m_Span = span;
    name->m_IsPlace = true;
    name->m_MutablePlace = mutablePlace;
    return name;
}
auto IsTrivialPlaceValue(const Expr& e) -> bool
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Null:
        return true;
    case Expr::Kind::Name:
        return e.m_LinkName.Empty() && e.m_Symbol >= 0 && !e.m_MutablePlace;
    case Expr::Kind::Move:
    case Expr::Kind::Member:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return static_cast<bool>(e.m_Constant);
    }
    return false;
}
auto IsPurePlaceBase(const Expr& e) -> bool
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Name:
        return e.m_LinkName.Empty() && e.m_Symbol >= 0 && !e.m_MutablePlace;
    case Expr::Kind::Member:
    case Expr::Kind::Dereference:
        return !e.m_Args.empty() && e.m_Args[0] && IsPurePlaceBase(*e.m_Args[0]);
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Null:
    case Expr::Kind::Move:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return false;
    }
    return false;
}
// CR-291: lift non-trivial base/index/pointer subexpressions of an awaited place
// into pre-suspension bindings saved in the async frame so polling after resume
// never re-runs side-effecting selectors (and never pins raw pointers into
// movable frame-local arrays across suspensions).
void LiftPlaceOperands(E& e, std::vector<S>& before, int& nextSymbol)
{
    if (!e)
    {
        return;
    }
    switch (e->m_Kind)
    {
    case Expr::Kind::Temporary:
        if (!e->m_Args.empty() && e->m_Args[0])
        {
            auto base = MakeTempLocal("$base", std::move(e->m_Args[0]), nextSymbol, true);
            const Span k_Span = base->m_Span;
            e = PlaceName(*base, k_Span, true);
            before.push_back(std::move(base));
        }
        break;
    case Expr::Kind::Member:
        if (!e->m_Args.empty() && e->m_Args[0])
        {
            auto& base = e->m_Args[0];
            if (base->m_Kind == Expr::Kind::Temporary && !base->m_Args.empty() && base->m_Args[0])
            {
                auto bound = MakeTempLocal("$base", std::move(base->m_Args[0]), nextSymbol, true);
                const Span k_Span = bound->m_Span;
                base = PlaceName(*bound, k_Span, true);
                before.push_back(std::move(bound));
            }
            else if (!base->m_IsPlace)
            {
                auto bound = MakeTempLocal("$base", std::move(base), nextSymbol, true);
                const Span k_Span = bound->m_Span;
                base = PlaceName(*bound, k_Span, true);
                before.push_back(std::move(bound));
            }
            else
            {
                LiftPlaceOperands(base, before, nextSymbol);
            }
        }
        break;
    case Expr::Kind::Index:
        if (e->m_Args.size() >= 2)
        {
            auto& base = e->m_Args[0];
            if (base)
            {
                if (base->m_Kind == Expr::Kind::Temporary && !base->m_Args.empty() && base->m_Args[0])
                {
                    auto bound = MakeTempLocal("$base", std::move(base->m_Args[0]), nextSymbol, true);
                    const Span k_Span = bound->m_Span;
                    base = PlaceName(*bound, k_Span, true);
                    before.push_back(std::move(bound));
                }
                else if (!base->m_IsPlace)
                {
                    auto bound = MakeTempLocal("$base", std::move(base), nextSymbol, true);
                    const Span k_Span = bound->m_Span;
                    base = PlaceName(*bound, k_Span, true);
                    before.push_back(std::move(bound));
                }
                else
                {
                    LiftPlaceOperands(base, before, nextSymbol);
                }
            }
            auto& index = e->m_Args[1];
            if (index && !IsTrivialPlaceValue(*index))
            {
                auto idx = MakeTempLocal("$idx", std::move(index), nextSymbol, false);
                const Span k_Span = idx->m_Span;
                index = PlaceName(*idx, k_Span, false);
                before.push_back(std::move(idx));
            }
        }
        break;
    case Expr::Kind::Dereference:
        if (!e->m_Args.empty() && e->m_Args[0])
        {
            auto& target = e->m_Args[0];
            if (target->m_Kind == Expr::Kind::Temporary && !target->m_Args.empty() && target->m_Args[0])
            {
                auto ptr = MakeTempLocal("$ptr", std::move(target->m_Args[0]), nextSymbol, false);
                const Span k_Span = ptr->m_Span;
                target = PlaceName(*ptr, k_Span, false);
                before.push_back(std::move(ptr));
            }
            else if (target->m_Type.NeedsCleanup())
            {
                // Owned smart pointer (e.g. `own Op`): never copy it into a temp binding.
                // Recurse so side-effecting index/base expressions inside `*boxes[next_idx()]` still lift.
                if (target->m_IsPlace)
                {
                    LiftPlaceOperands(target, before, nextSymbol);
                }
                else
                {
                    auto ptr = MakeTempLocal("$ptr", std::move(target), nextSymbol, false);
                    const Span k_Span = ptr->m_Span;
                    target = PlaceName(*ptr, k_Span, false);
                    before.push_back(std::move(ptr));
                }
            }
            else if (!IsPurePlaceBase(*target))
            {
                auto ptr = MakeTempLocal("$ptr", std::move(target), nextSymbol, false);
                const Span k_Span = ptr->m_Span;
                target = PlaceName(*ptr, k_Span, false);
                before.push_back(std::move(ptr));
            }
        }
        break;
    case Expr::Kind::Name:
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Null:
    case Expr::Kind::Move:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::MethodCall:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        break;
    }
}
} // namespace

void Transform::Refuse(const std::string& what, Span span)
{
    FailNonthrowing(
        "E0901", what + " is not implemented yet in an `async fn`; " + "bind the awaited value with `let` first", span);
}
// `$awaitN` read back where the `await` stood (moved out when it owns a resource).
auto Transform::Read(const Stmt& binding, Span span) -> E
{
    auto name = MakeExpr();
    name->m_Kind = Expr::Kind::Name;
    name->m_Text = binding.m_Name;
    name->m_Symbol = binding.m_Symbol;
    name->m_Type = binding.m_Type;
    name->m_Span = span;
    name->m_IsPlace = true;
    if (!binding.m_Type.NeedsCleanup() && !binding.m_Type.ContainsLinear())
    {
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
void Transform::Suspension(Stmt& st, std::vector<S>& before)
{
    Lift(st.m_Expr->m_Args[0], before, false);
    if (Aborted())
    {
        return;
    }
    if (st.m_Expr->m_Args[0] && st.m_Expr->m_Args[0]->m_IsPlace)
    {
        LiftPlaceOperands(st.m_Expr->m_Args[0], before, m_Next);
        if (Aborted())
        {
            return;
        }
    }
    if (st.m_Kind != Stmt::Kind::Binding)
    {
        st.m_Kind = Stmt::Kind::Binding;
        st.m_Name = "$await" + std::to_string(m_Awaits);
        st.m_Type = st.m_Expr->m_Type;
        st.m_Symbol = m_Next++;
        st.m_MutableBinding = false;
    }
    st.m_Expr->m_Symbol = m_Next++;
    ++m_Awaits;
}
// A fresh local `let <name> = value;` (lowering gives it a frame slot like any binding).
auto Transform::Local(const std::string& name, E value) -> S
{
    auto st = MakeStmt();
    st->m_Kind = Stmt::Kind::Binding;
    st->m_Span = value->m_Span;
    st->m_Name = name + std::to_string(m_Next);
    st->m_Type = value->m_Type;
    st->m_Symbol = m_Next++;
    st->m_Expr = std::move(value);
    return st;
}
// D1118: an `if c { .. } else { .. }` expression (text "if", a bool value match) whose arms
// await; D1124: also an `if let PATTERN = v` or value `match` expression.
auto Transform::IfAwaits(const Expr& e) -> bool
{
    return e.m_Kind == Expr::Kind::Match && !e.m_StatementMatch && !e.m_Args.empty() &&
           std::any_of(e.m_Arms.begin(), e.m_Arms.end(),
                       [](const auto& arm)
                       {
                           return ArmAwaits(*arm);
                       });
}
// An awaiting `if` / `match` expression `e` would lift (not inside another one's arms: those
// lift into the arm's statements).
auto Transform::HoldsAwaitingIf(const Expr& e) -> bool
{
    if (IfAwaits(e))
    {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Match)
    {
        return !e.m_Args.empty() && e.m_Args[0] && HoldsAwaitingIf(*e.m_Args[0]);
    }
    return std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [](const auto& a)
                       {
                           return a && HoldsAwaitingIf(*a);
                       }) ||
           (e.m_UpdateBase && HoldsAwaitingIf(*e.m_UpdateBase));
}
// Review 1 (D1118 / D1124): an operand evaluated before a lifted awaiting `if` / `match`
// stays in place, so it runs after the arms; it is unaffected when no arm can change it:
// constants, reads of immutable locals (fresh `$await` / `$if` slots included) and their
// fields (not through `&mut` or a raw pointer).
auto Transform::Inert(const Expr& e) -> bool
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Null:
        return true;
    case Expr::Kind::Name:
        return !e.m_IsPlace || !e.m_MutablePlace;
    case Expr::Kind::Move:
        return !e.m_Args.empty() && e.m_Args[0]->m_Kind == Expr::Kind::Name && Inert(*e.m_Args[0]);
    case Expr::Kind::Member:
        return !e.m_Args.empty() && e.m_Args[0]->m_Type.m_Form != Type::Form::MutableReference &&
               !e.m_Args[0]->m_Type.Pointer() && Inert(*e.m_Args[0]);
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return static_cast<bool>(e.m_Constant);
    }
    return false;
}
// A copyable operand evaluated before the lifted `if` (`x`, `x + s.v`; no call runs there:
// an await after a call is refused first) is evaluated into a fresh slot first (`let $argN
// = x;`), so it keeps its place in the evaluation order.
auto Transform::CopiedRead(const Expr& e) -> bool
{
    return e.m_Type.Copyable() && !e.m_Type.NeedsCleanup() && e.m_Kind != Expr::Kind::Move && !ExpressionAwaits(e);
}
// D1118: makes each arm of the awaiting `if` expression `e` suspend in its own statements.
// The condition is bound first (`let $ifN = c;`), so no temporary of the statement is in
// flight when an arm suspends; an arm's value that awaits is lifted into the arm's
// statements (`{ ..; let $awaitN = await op; $awaitN }`), and an `else if` nests the same
// way. Lowering takes the arm statements in the arm's scope (arm_statements), so each
// suspension is an ordinary suspension statement.
// D1124: an `if let PATTERN = v` / `match` scrutinee stays in place (its arms bind into it,
// as for a `match` statement); a temporary one that owns a resource is refused like there.
void Transform::IfArms(Expr& e, std::vector<S>& before)
{
    if (Aborted())
    {
        return;
    }
    Lift(e.m_Args[0], before, false);
    if (Aborted())
    {
        return;
    }
    if (e.m_Text != "if")
    {
        if (!e.m_Args[0]->m_IsPlace && e.m_Args[0]->m_Type.NeedsCleanup())
        {
            Refuse("an `await` in an arm of a `match` on a temporary that owns a resource", e.m_Span);
            return;
        }
    }
    else if (e.m_Args[0]->m_Kind != Expr::Kind::Name && e.m_Args[0]->m_Kind != Expr::Kind::Boolean)
    {
        auto condition = Local("$if", std::move(e.m_Args[0]));
        e.m_Args[0] = Read(*condition, condition->m_Span);
        before.push_back(std::move(condition));
    }
    for (auto& arm : e.m_Arms)
    {
        if (!ArmAwaits(*arm))
        {
            continue;
        }
        if (arm->m_Guard && ExpressionAwaits(*arm->m_Guard))
        {
            Refuse("an `await` in a match guard", arm->m_Guard->m_Span);
            return;
        }
        if (arm->m_Body)
        {
            Nested(arm->m_Body);
            if (Aborted())
            {
                return;
            }
        }
        if (arm->m_Expr && ExpressionAwaits(*arm->m_Expr))
        {
            std::vector<S> value;
            if (IfAwaits(*arm->m_Expr))
            {
                IfArms(*arm->m_Expr, value); // `else if`: the nested value stays in place
            }
            else
            {
                Lift(arm->m_Expr, value, false);
            }
            if (Aborted())
            {
                return;
            }
            if (!arm->m_Body)
            {
                arm->m_Body = MakeStmt();
                arm->m_Body->m_Kind = Stmt::Kind::Block;
                arm->m_Body->m_Span = arm->m_Expr->m_Span;
            }
            for (auto& part : value)
            {
                arm->m_Body->m_Statements.push_back(std::move(part));
            }
        }
    }
}
void Transform::Lift(E& e, std::vector<S>& before, bool conditional)
{
    if (Aborted() || !e || !ExpressionAwaits(*e))
    {
        return;
    }
    if (e->m_Kind == Expr::Kind::Await)
    {
        if (conditional)
        {
            Refuse("an `await` that runs only on some paths of an expression (`&&`, `||`, "
                   "`??`)",
                   e->m_Span);
            return;
        }
        const Span k_Span = e->m_Span;
        auto st = MakeStmt();
        st->m_Kind = Stmt::Kind::Binding;
        st->m_Span = k_Span;
        st->m_Name = "$await" + std::to_string(m_Awaits);
        st->m_Type = e->m_Type;
        st->m_Symbol = m_Next++;
        st->m_Expr = std::move(e);
        Suspension(*st, before);
        if (Aborted())
        {
            return;
        }
        e = Read(*st, k_Span);
        before.push_back(std::move(st));
        return;
    }
    if (IfAwaits(*e))
    {
        if (conditional)
        {
            Refuse("an `await` that runs only on some paths of an expression (`&&`, `||`, "
                   "`??`)",
                   e->m_Span);
            return;
        }
        IfArms(*e, before);
        if (Aborted())
        {
            return;
        }
        // The value waits in its own slot, so what the statement evaluates around the `if`
        // (`x + if c { await a } else { b }`) runs after the arms, like a lifted `await`.
        auto st = Local("$if", std::move(e));
        e = Read(*st, st->m_Span);
        before.push_back(std::move(st));
        return;
    }
    const bool k_ShortCircuit =
        e->m_Kind == Expr::Kind::Binary && (e->m_Text == "&&" || e->m_Text == "||" || e->m_Text == "??");
    const bool k_First = e->m_OperandsFirst && e->m_Args.size() > 1;
    bool effects = false;
    for (size_t step = 0; step < e->m_Args.size(); ++step)
    {
        const size_t k_Idx = k_First ? (step + 1) % e->m_Args.size() : step;
        auto& a = e->m_Args[k_Idx];
        if (!a)
        {
            continue;
        }
        if (effects && ExpressionAwaits(*a))
        {
            Refuse("an `await` after a call in the same expression", a->m_Span);
            return;
        }
        if (HoldsAwaitingIf(*a))
        {
            // operands_first (`a.f(b)` taking b first): args[1..] run before args[0].
            for (size_t j = 0; j < e->m_Args.size(); ++j)
            {
                const bool k_BeforeA = k_First ? (k_Idx == 0 ? j > 0 : j > 0 && j < k_Idx) : j < k_Idx;
                auto& earlier = e->m_Args[j];
                if (!k_BeforeA || !earlier || Inert(*earlier))
                {
                    continue;
                }
                if (!CopiedRead(*earlier))
                {
                    Refuse("an `if` / `match` expression whose arms await, after an operand "
                           "of the same expression its arms may change",
                           a->m_Span);
                    return;
                }
                auto copy = Local("$arg", std::move(earlier));
                earlier = Read(*copy, copy->m_Span);
                before.push_back(std::move(copy));
            }
        }
        Lift(a, before, conditional || (k_ShortCircuit && k_Idx > 0));
        if (Aborted())
        {
            return;
        }
        effects = effects || ExpressionCalls(*a);
    }
    if (e->m_UpdateBase)
    {
        if (effects && ExpressionAwaits(*e->m_UpdateBase))
        {
            Refuse("an `await` after a call in the same expression", e->m_UpdateBase->m_Span);
            return;
        }
        if (HoldsAwaitingIf(*e->m_UpdateBase))
        {
            for (auto& earlier : e->m_Args)
            {
                if (!earlier || Inert(*earlier))
                {
                    continue;
                }
                if (!CopiedRead(*earlier))
                {
                    Refuse("an `if` / `match` expression whose arms await, after an operand "
                           "of the same expression its arms may change",
                           e->m_UpdateBase->m_Span);
                    return;
                }
                auto copy = Local("$arg", std::move(earlier));
                earlier = Read(*copy, copy->m_Span);
                before.push_back(std::move(copy));
            }
        }
        Lift(e->m_UpdateBase, before, conditional);
    }
}
void Transform::Nested(S& body)
{
    if (Aborted() || !body)
    {
        return;
    }
    if (body->m_Kind == Stmt::Kind::Block)
    {
        Block(body->m_Statements);
        return;
    }
    std::vector<S> before;
    Statement(body, before);
    if (Aborted() || before.empty())
    {
        return;
    }
    auto wrapped = MakeStmt();
    wrapped->m_Kind = Stmt::Kind::Block;
    wrapped->m_Span = body->m_Span;
    before.push_back(std::move(body));
    wrapped->m_Statements = std::move(before);
    body = std::move(wrapped);
}
void Transform::Statement(S& st, std::vector<S>& before)
{
    if (Aborted())
    {
        return;
    }
    switch (st->m_Kind)
    {
    case Stmt::Kind::Block:
        Block(st->m_Statements);
        break;
    case Stmt::Kind::Binding:
    case Stmt::Kind::Expression:
    case Stmt::Kind::Discard:
        if (st->m_Kind == Stmt::Kind::Binding && st->m_AsyncLet)
        {
            m_HasAsyncLet = true;
            ++m_Awaits;
            Lift(st->m_Expr, before, false);
        }
        else if (st->m_Expr && st->m_Expr->m_Kind == Expr::Kind::Await && !st->m_DestructureEnd)
        {
            const bool k_Discarded = st->m_Kind != Stmt::Kind::Binding;
            Suspension(*st, before);
            if (!Aborted() && k_Discarded)
            {
                // Preserve discarded await result lifetime: end its scope immediately after resumption.
                auto wrapped = MakeStmt();
                wrapped->m_Kind = Stmt::Kind::Block;
                wrapped->m_Span = st->m_Span;
                for (auto& b : before)
                {
                    wrapped->m_Statements.push_back(std::move(b));
                }
                before.clear();
                wrapped->m_Statements.push_back(std::move(st));
                st = std::move(wrapped);
            }
        }
        else if (st->m_Expr && IfAwaits(*st->m_Expr))
        {
            IfArms(*st->m_Expr, before); // the whole value: it stays in place (D1118)
        }
        else
        {
            Lift(st->m_Expr, before, false);
        }
        break;
    case Stmt::Kind::Assign:
        if (st->m_Place && ExpressionAwaits(*st->m_Place))
        {
            Refuse("an `await` in an assignment's place", st->m_Place->m_Span);
            return;
        }
        Lift(st->m_Expr, before, false);
        break;
    case Stmt::Kind::Return:
        Lift(st->m_Expr, before, false);
        break;
    case Stmt::Kind::If:
    case Stmt::Kind::IfLet:
        Lift(st->m_Condition, before, false);
        if (Aborted())
        {
            return;
        }
        Nested(st->m_Body);
        Nested(st->m_Otherwise);
        break;
    case Stmt::Kind::While:
    case Stmt::Kind::For:
        if (st->m_Init)
        {
            Statement(st->m_Init, before);
            if (Aborted())
            {
                return;
            }
        }
        if ((st->m_Condition && ExpressionAwaits(*st->m_Condition)) ||
            (st->m_Increment && StatementAwaits(*st->m_Increment)))
        {
            Refuse("an `await` in a loop condition or step", st->m_Span);
            return;
        }
        Nested(st->m_Body);
        break;
    case Stmt::Kind::Match:
    {
        auto& m = *st->m_Expr;
        if (m.m_Kind != Expr::Kind::Match)
        {
            Lift(st->m_Expr, before, false);
            break;
        }
        Lift(m.m_Args[0], before, false);
        if (Aborted())
        {
            return;
        }
        const auto& scrutinee = *m.m_Args[0];
        for (auto& arm : m.m_Arms)
        {
            if (arm->m_Guard && ExpressionAwaits(*arm->m_Guard))
            {
                Refuse("an `await` in a `match` guard", arm->m_Guard->m_Span);
                return;
            }
            if (arm->m_Expr && arm->m_Body && ExpressionAwaits(*arm->m_Expr))
            {
                Refuse("an `await` in a `match` arm value after its statements", arm->m_Span);
                return;
            }
            if (arm->m_Expr && !arm->m_Body && ExpressionAwaits(*arm->m_Expr))
            {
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
            if (arm->m_Body && StatementAwaits(*arm->m_Body) && !scrutinee.m_IsPlace && scrutinee.m_Type.NeedsCleanup())
            {
                Refuse("an `await` in an arm of a `match` on a temporary that owns a resource", arm->m_Span);
                return;
            }
            Nested(arm->m_Body);
            if (Aborted())
            {
                return;
            }
        }
        break;
    }
    case Stmt::Kind::Defer:
        if (m_TransformDeferDepth == 0 && IsDeferAwait(*st))
        {
            ++m_TransformDeferDepth;
            m_HasDeferAwait = true;
            std::vector<S> innerBefore;
            Suspension(*st->m_Body, innerBefore);
            --m_TransformDeferDepth;
            if (!Aborted() && !innerBefore.empty())
            {
                Refuse("a `defer await` with a non-trivial place or nested `await`", st->m_Span);
                return;
            }
            break;
        }
        if (StatementAwaits(*st))
        {
            Refuse("an `await` in a `defer`", st->m_Span);
            return;
        }
        break;
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
    case Stmt::Kind::ConstFor:
        break;
    }
}
void Transform::Block(std::vector<S>& statements)
{
    std::vector<S> out;
    out.reserve(statements.size());
    for (auto& st : statements)
    {
        std::vector<S> before;
        Statement(st, before);
        if (Aborted())
        {
            return;
        }
        for (auto& b : before)
        {
            out.push_back(std::move(b));
        }
        out.push_back(std::move(st));
    }
    statements = std::move(out);
}

} // namespace Agni::AsyncInternal
