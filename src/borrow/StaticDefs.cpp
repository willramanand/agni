#include "borrow/StaticDefs.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni::BorrowInternal
{

MayDefs::MayDefs(const Function& function, const Program& program) : m_Program(program)
{
    for (const auto& parameter : function.m_Parameters)
    {
        Node(parameter.m_Symbol);
        if (parameter.m_Symbol >= 0 && parameter.m_Type.ContainsBorrow())
        {
            m_Parameters.push_back(parameter.m_Symbol);
        }
    }
    if (function.m_Body)
    {
        Statement(*function.m_Body);
    }
}

void MayDefs::SlotMembers(const Stmt& st, std::vector<int>& out)
{
    // A place through a value no reference reached (`*c_call() = 0`: class -1)
    // names no local's storage.
    if (const auto k_Slot = m_Slots.find(&st); k_Slot != m_Slots.end() && k_Slot->second >= 0)
    {
        const uint32_t k_Root = Find(static_cast<uint32_t>(k_Slot->second));
        AppendMembers(k_Root, out);
        // A parameter's referent is no local: its facts live on the parameter's own
        // local, so a write through a reborrow of it (`let c = &mut s.n; *c = 1`, a
        // `&mut` match payload) defines the parameter too (DF.4a debt: CROSSCHECK
        // E9000 otherwise).
        for (const int k_Parameter : m_Parameters)
        {
            std::unordered_set<uint32_t> seen;
            for (uint32_t c = Find(m_Nodes.at(k_Parameter)); seen.insert(c).second;)
            {
                if (m_Pointee[c] < 0)
                {
                    break;
                }
                c = Find(static_cast<uint32_t>(m_Pointee[c]));
                if (c == k_Root)
                {
                    out.push_back(k_Parameter);
                    break;
                }
            }
        }
    }
}

void MayDefs::ReachMembers(int symbol, std::vector<int>& out)
{
    const auto k_At = m_Nodes.find(symbol);
    if (k_At == m_Nodes.end())
    {
        return;
    }
    std::unordered_set<uint32_t> seen;
    for (uint32_t c = Find(k_At->second); seen.insert(c).second;)
    {
        AppendMembers(c, out);
        if (m_Pointee[c] < 0)
        {
            break;
        }
        c = Find(static_cast<uint32_t>(m_Pointee[c]));
    }
}

void MayDefs::Named(const Expr& e, std::vector<int>& out)
{
    // A checker temporary (rvalue receiver / scrutinee / array base) is defined
    // here too.
    if ((e.m_Kind == Expr::Kind::Name || e.m_Kind == Expr::Kind::Temporary) && e.m_Symbol >= 0)
    {
        out.push_back(e.m_Symbol);
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg)
        {
            Named(*arg, out);
        }
    }
    if (e.m_UpdateBase)
    {
        Named(*e.m_UpdateBase, out);
    }
    for (const auto& arm : e.m_Arms)
    {
        for (const int k_Symbol : arm->m_Symbols)
        {
            if (k_Symbol >= 0)
            {
                out.push_back(k_Symbol);
            }
        }
        if (arm->m_Guard)
        {
            Named(*arm->m_Guard, out);
        }
        if (arm->m_Expr)
        {
            Named(*arm->m_Expr, out);
        }
        if (arm->m_Body)
        { // RF2.d.2 (D1068): a value match's leaving block arm
            for (const auto& st : arm->m_Body->m_Statements)
            {
                if (!st)
                {
                    continue;
                }
                if (st->m_Symbol >= 0)
                {
                    out.push_back(st->m_Symbol);
                }
                for (const E* inner : {&st->m_Place, &st->m_Expr, &st->m_Condition})
                {
                    if (*inner)
                    {
                        Named(**inner, out);
                    }
                }
            }
        }
    }
}

void MayDefs::AppendMembers(uint32_t root, std::vector<int>& out)
{
    if (m_Members.empty())
    { // classes are final once built: group the locals once
        for (const auto& [k_Symbol, k_At] : m_Nodes)
        {
            m_Members[Find(k_At)].push_back(k_Symbol);
        }
    }
    if (const auto k_Found = m_Members.find(root); k_Found != m_Members.end())
    {
        out.insert(out.end(), k_Found->second.begin(), k_Found->second.end());
    }
}

auto MayDefs::Find(uint32_t x) -> uint32_t
{
    while (m_Parent[x] != x)
    {
        m_Parent[x] = m_Parent[m_Parent[x]];
        x = m_Parent[x];
    }
    return x;
}

auto MayDefs::Fresh() -> int32_t
{
    const auto k_Id = static_cast<uint32_t>(m_Parent.size());
    m_Parent.push_back(k_Id);
    m_Size.push_back(1);
    m_Pointee.push_back(-1);
    return static_cast<int32_t>(k_Id);
}

auto MayDefs::Node(int symbol) -> int32_t
{
    if (symbol < 0)
    {
        return Fresh();
    }
    if (const auto k_At = m_Nodes.find(symbol); k_At != m_Nodes.end())
    {
        return static_cast<int32_t>(Find(k_At->second));
    }
    const int32_t k_Id = Fresh();
    m_Nodes.emplace(symbol, static_cast<uint32_t>(k_Id));
    return k_Id;
}

auto MayDefs::Unify(int32_t a, int32_t b) -> int32_t
{
    if (a < 0)
    {
        return b;
    }
    if (b < 0)
    {
        return a;
    }
    std::vector<std::pair<uint32_t, uint32_t>> todo{{static_cast<uint32_t>(a), static_cast<uint32_t>(b)}};
    while (!todo.empty())
    {
        auto [x, y] = todo.back();
        todo.pop_back();
        x = Find(x);
        y = Find(y);
        if (x == y)
        {
            continue;
        }
        if (m_Size[x] < m_Size[y])
        {
            std::swap(x, y);
        }
        m_Parent[y] = x;
        m_Size[x] += m_Size[y];
        if (m_Pointee[x] < 0)
        {
            m_Pointee[x] = m_Pointee[y];
        }
        else if (m_Pointee[y] >= 0)
        {
            todo.emplace_back(static_cast<uint32_t>(m_Pointee[x]), static_cast<uint32_t>(m_Pointee[y]));
        }
    }
    return static_cast<int32_t>(Find(static_cast<uint32_t>(a)));
}

auto MayDefs::Deref(int32_t c) -> int32_t
{
    if (c < 0)
    {
        return -1;
    }
    const uint32_t k_At = Find(static_cast<uint32_t>(c));
    if (m_Pointee[k_At] < 0)
    {
        const int32_t k_Next = Fresh();
        m_Pointee[Find(static_cast<uint32_t>(c))] = k_Next;
        return k_Next;
    }
    return static_cast<int32_t>(Find(static_cast<uint32_t>(m_Pointee[k_At])));
}

auto MayDefs::Owner(const Expr& e) -> bool
{
    return e.m_Type.m_Form == Type::Form::Owner;
}

auto MayDefs::Address(const Expr& e) -> int32_t
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Name:
        return Node(e.m_Symbol);
    case Expr::Kind::Member:
    case Expr::Kind::Index:
    case Expr::Kind::Subslice:
    case Expr::Kind::Length:
    {
        for (size_t i = 1; i < e.m_Args.size(); ++i)
        {
            Value(*e.m_Args[i]);
        }
        const auto& base = *e.m_Args[0];
        return base.m_Type.Reference() ? Value(base) : Address(base);
    }
    case Expr::Kind::Dereference:
        return Owner(*e.m_Args[0]) ? Address(*e.m_Args[0]) : Value(*e.m_Args[0]);
    case Expr::Kind::Temporary:
        Value(e);
        return Node(e.m_Symbol);
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Move:
    case Expr::Kind::MethodCall:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
    {
        const int32_t k_Contents = Value(e);
        const int32_t k_Slot = Fresh();
        m_Pointee[static_cast<size_t>(k_Slot)] = k_Contents;
        return k_Slot;
    }
    }
}

auto MayDefs::Value(const Expr& e) -> int32_t
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Name:
        return e.m_Symbol >= 0 ? Deref(Node(e.m_Symbol)) : -1;
    case Expr::Kind::Borrow:
        return Address(*e.m_Args[0]);
    case Expr::Kind::Subslice: // HX1.2: a view points into its base's storage (like
                               // a borrow)
        return Address(e);
    case Expr::Kind::RawAddress: // HX1.2: `&raw mut v` points to v's storage
        return Address(*e.m_Args[0]);
    case Expr::Kind::Temporary:
    {
        const int32_t k_V = Value(*e.m_Args[0]);
        Bind(e.m_Symbol, k_V, false);
        return k_V;
    }
    case Expr::Kind::Dereference:
        return Owner(*e.m_Args[0]) ? Value(*e.m_Args[0]) : Deref(Value(*e.m_Args[0]));
    case Expr::Kind::Member:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
        return Deref(Address(e));
    case Expr::Kind::Match:
    {
        const int32_t k_Scrutinee = Value(*e.m_Args[0]);
        int32_t joined = -1;
        for (const auto& arm : e.m_Arms)
        {
            for (const int k_Symbol : arm->m_Symbols)
            {
                Bind(k_Symbol, k_Scrutinee, e.m_Args[0]->m_Type.Reference());
            }
            if (arm->m_Guard)
            {
                Value(*arm->m_Guard);
            }
            if (arm->m_Body)
            { // D1107: an `if` arm's statements run before its
              // value
                Statement(*arm->m_Body);
            }
            if (arm->m_Expr)
            {
                joined = Unify(joined, Value(*arm->m_Expr));
            }
        }
        return joined;
    }
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Move:
    case Expr::Kind::MethodCall:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::PointerMethod:
    {
        if (e.m_Kind == Expr::Kind::Integer)
        {
            return -1;
        }
        const bool k_Call = e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall;
        int32_t joined = -1;
        for (const auto& arg : e.m_Args)
        {
            if (!arg)
            {
                continue;
            }
            const int32_t k_V = Value(*arg);
            joined = Unify(joined, k_V);
            if (k_Call && k_V >= 0)
            {
                joined = Unify(joined, Deref(joined));
            }
        }
        if (e.m_UpdateBase)
        {
            joined = Unify(joined, Value(*e.m_UpdateBase));
        }
        return joined;
    }
    }
}

void MayDefs::Bind(int symbol, int32_t source, bool borrowed)
{
    if (symbol < 0)
    {
        return;
    }
    const int32_t k_Mine = Deref(Node(symbol));
    Unify(k_Mine, source);
    if (borrowed)
    {
        Unify(k_Mine, Deref(source));
    }
}

auto MayDefs::Indirect(const Expr& e) -> bool
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Dereference:
        return !Owner(*e.m_Args[0]) || Indirect(*e.m_Args[0]);
    case Expr::Kind::Member:
    case Expr::Kind::Index:
    case Expr::Kind::Subslice:
        return e.m_Args[0]->m_Type.Reference() || Indirect(*e.m_Args[0]);
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Name:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Move:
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
    case Expr::Kind::Length:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return false;
    }
}

void MayDefs::Statement(const Stmt& st)
{
    switch (st.m_Kind)
    {
    case Stmt::Kind::Binding:
        if (st.m_Expr)
        {
            Bind(st.m_Symbol, Value(*st.m_Expr), false);
        }
        if (st.m_Symbol >= 0 && st.m_Type.Pointer())
        {
            // HX1.2: a place through a raw pointer roots at the pointer, like a
            // parameter's referent at the parameter (`let m = &mut *p; m.x = 1`
            // defines p).
            m_Parameters.push_back(st.m_Symbol);
        }
        break;
    case Stmt::Kind::Assign:
    {
        const int32_t k_V = st.m_Expr ? Value(*st.m_Expr) : -1;
        const int32_t k_Slot = Address(*st.m_Place);
        Unify(Deref(k_Slot), k_V);
        // Replacing an executor also invalidates the registrations of its
        // tasks. spawn_in has unified their storage classes with its own.
        if (Indirect(*st.m_Place) || m_Program.IsLangItem(LangItem::LocalExecutor, st.m_Place->m_Type))
        {
            m_Slots[&st] = k_Slot;
        }
        break;
    }
    case Stmt::Kind::IfLet:
    {
        const int32_t k_V = Value(*st.m_Condition);
        Bind(st.m_Symbol, k_V, false);
        break;
    }
    case Stmt::Kind::Block:
    case Stmt::Kind::Expression:
    case Stmt::Kind::If:
    case Stmt::Kind::While:
    case Stmt::Kind::For:
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
    case Stmt::Kind::Defer:
    case Stmt::Kind::Match:
    case Stmt::Kind::Discard:
    case Stmt::Kind::ConstFor:
        for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
        {
            if (*e)
            {
                Value(**e);
            }
        }
        break;
    }
    for (const auto& child : st.m_Statements)
    {
        Statement(*child);
    }
    for (const Stmt* child : {st.m_Init.Get(), st.m_Body.Get(), st.m_Otherwise.Get(), st.m_Increment.Get()})
    {
        if (child)
        {
            Statement(*child);
        }
    }
}

StaticDefs::StaticDefs(MayDefs& classes, const BorrowCfg::Forward& graph, bool skipM)
{
    using BorrowCfg::Step;
    std::vector<int> row;
    for (uint32_t bi = 0; bi < graph.m_Blocks.size(); ++bi)
    {
        m_FirstRow.push_back(static_cast<uint32_t>(m_Offsets.size()));
        for (const auto& step : graph.BlockSteps(bi))
        {
            row.clear();
            switch (step.m_Kind)
            {
            case Step::Kind::Simple:
                Statement(classes, *step.m_Stmt, row, skipM);
                break;
            case Step::Kind::Close:
            {
                const auto k_Scope = graph.ScopeSymbols(step.m_Scope);
                row.insert(row.end(), k_Scope.begin(), k_Scope.begin() + step.m_Count);
                break;
            }
            case Step::Kind::ArmExpr:
                Expression(classes, *step.m_Arm->m_Expr, row, skipM);
                break;
            case Step::Kind::ArmGuard:
                Expression(classes, *step.m_Arm->m_Guard, row, skipM);
                break;
            case Step::Kind::Return:
            case Step::Kind::ReturnEval:
                if (step.m_Stmt->m_Expr)
                {
                    Expression(classes, *step.m_Stmt->m_Expr, row, skipM);
                }
                break;
            case Step::Kind::ReturnFinish:
            case Step::Kind::Enter:
            case Step::Kind::Prune:
            case Step::Kind::ClearHeld:
            case Step::Kind::LoopExit:
            case Step::Kind::End: // Enter / Prune / ClearHeld / LoopExit / End: deaths only
                break;
            }
            Add(row);
        }
        row.clear();
        if (graph.m_Blocks[bi].m_Stmt && graph.m_Blocks[bi].m_Branch != BorrowCfg::ForwardBlock::Branch::Goto)
        {
            Statement(classes, *graph.m_Blocks[bi].m_Stmt, row, skipM);
        }
        Add(row);
    }
    m_Offsets.push_back(static_cast<uint32_t>(m_Defs.size()));
}

void StaticDefs::Statement(MayDefs& classes, const Stmt& st, std::vector<int>& row, bool skipM)
{
    if (st.m_Symbol >= 0)
    {
        row.push_back(st.m_Symbol);
    }
    for (const E* e : {&st.m_Place, &st.m_Expr, &st.m_Condition})
    {
        if (*e)
        {
            Expression(classes, **e, row, skipM);
        }
    }
    if (!skipM && st.m_Kind == Stmt::Kind::Assign)
    {
        classes.SlotMembers(st, row);
    }
    // D419: `if let v = &opt` / `= r` binds into the referent (as a borrowed
    // match).
    if (!skipM && st.m_Kind == Stmt::Kind::IfLet && st.m_Condition && st.m_Condition->m_Type.Reference())
    {
        std::vector<int> scrutinee;
        MayDefs::Named(*st.m_Condition, scrutinee);
        for (const int k_Symbol : scrutinee)
        {
            classes.ReachMembers(k_Symbol, row);
        }
    }
}

void StaticDefs::Calls(MayDefs& classes, const Expr& e, std::vector<int>& row)
{
    // D419: a borrowed `match` scrutinee's payload bindings write the referent's
    // local (the classes its references reach), like a call's `&mut` argument.
    // sp6j slice 2: a read through a reference (`*q` of a Result) may write the
    // referent (its result obligation is observed), so a dereference reaches like
    // one too.
    const bool k_Borrowed = (e.m_Kind == Expr::Kind::Match || e.m_Kind == Expr::Kind::Dereference) &&
                            !e.m_Args.empty() && e.m_Args[0] && e.m_Args[0]->m_Type.Reference();
    if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall || k_Borrowed)
    {
        std::vector<int> args;
        for (const auto& arg : e.m_Args)
        {
            if (arg)
            {
                MayDefs::Named(*arg, args);
            }
        }
        for (const int k_Symbol : args)
        {
            classes.ReachMembers(k_Symbol, row);
        }
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg)
        {
            Calls(classes, *arg, row);
        }
    }
    if (e.m_UpdateBase)
    {
        Calls(classes, *e.m_UpdateBase, row);
    }
    for (const auto& arm : e.m_Arms)
    {
        if (arm->m_Guard)
        {
            Calls(classes, *arm->m_Guard, row);
        }
        if (arm->m_Expr)
        {
            Calls(classes, *arm->m_Expr, row);
        }
        if (arm->m_Body)
        { // RF2.d.2 (D1068): a value match's leaving block arm
            for (const auto& st : arm->m_Body->m_Statements)
            {
                if (!st)
                {
                    continue;
                }
                for (const E* inner : {&st->m_Place, &st->m_Expr, &st->m_Condition})
                {
                    if (*inner)
                    {
                        Calls(classes, **inner, row);
                    }
                }
                if (st->m_Kind == Stmt::Kind::Assign)
                {
                    classes.SlotMembers(*st, row);
                }
            }
        }
    }
}

ShareForest::ShareForest(const BorrowCfg::Forward& graph, const StaticDefs& defs)
{
    const auto& blocks = graph.m_Blocks;
    const auto k_Count = static_cast<uint32_t>(blocks.size());
    std::vector<uint32_t> innermost(k_Count, k_None);
    std::vector<uint32_t> rep(k_Count);
    std::vector<uint32_t> stamp(k_Count, k_None);
    std::vector<uint32_t> stack;
    m_Parent.assign(k_Count, k_None);
    m_Head.assign(k_Count, false);
    for (uint32_t b = 0; b < k_Count; ++b)
    {
        rep[b] = b;
    }
    const auto k_Find = [&](uint32_t b)
    {
        uint32_t root = b;
        while (rep[root] != root)
        {
            root = rep[root];
        }
        while (rep[b] != root)
        {
            b = std::exchange(rep[b], root);
        }
        return root;
    };
    for (uint32_t h = k_Count; h-- > 0;)
    {
        const auto k_Preds = graph.BlockPredecessors(h);
        if (!blocks[h].m_LoopHead || k_Preds.empty())
        {
            continue;
        }
        m_Head[h] = true;
        innermost[h] = h;
        stamp[h] = h;
        for (size_t i = 1; i < k_Preds.size(); ++i)
        {
            const uint32_t k_X = k_Find(k_Preds[i].m_From);
            if (stamp[k_X] != h)
            {
                stamp[k_X] = h;
                stack.push_back(k_X);
            }
        }
        while (!stack.empty())
        {
            const uint32_t k_X = stack.back();
            stack.pop_back();
            if (m_Head[k_X])
            {
                m_Parent[k_X] = h;
            }
            else
            {
                innermost[k_X] = h;
            }
            rep[k_X] = h;
            const auto k_XPreds = graph.BlockPredecessors(k_X);
            m_Units += 1 + k_XPreds.size();
            for (const auto& edge : k_XPreds)
            {
                const uint32_t k_Y = k_Find(edge.m_From);
                if (stamp[k_Y] != h)
                {
                    stamp[k_Y] = h;
                    stack.push_back(k_Y);
                }
            }
        }
        if (k_Find(k_Preds[0].m_From) == h)
        { // irreducible: no sharing anywhere
            m_Head.assign(k_Count, false);
            return;
        }
    }
    // Layout (borrow/ssa.cc): each loop's blocks and inner loops in block order.
    const uint32_t k_Root = k_Count;
    std::vector<std::vector<uint32_t>> children(k_Count + 1);
    for (uint32_t b = 0; b < k_Count; ++b)
    {
        if (m_Head[b])
        {
            children[m_Parent[b] == k_None ? k_Root : m_Parent[b]].push_back(k_Count + 1 + b);
            children[b].push_back(b);
        }
        else
        {
            children[innermost[b] == k_None ? k_Root : innermost[b]].push_back(b);
        }
    }
    m_Position.assign(k_Count, k_None);
    m_Low.assign(k_Count, k_None);
    m_High.assign(k_Count, 0);
    uint32_t nextPosition = 0;
    std::vector<std::pair<uint32_t, size_t>> walk{{k_Root, 0}};
    while (!walk.empty())
    {
        auto& [node, next] = walk.back();
        if (next == children[node].size())
        {
            if (node != k_Root && m_Low[node] != k_None)
            {
                m_High[node] = nextPosition - 1;
            }
            walk.pop_back();
            continue;
        }
        const uint32_t k_Item = children[node][next++];
        if (k_Item > k_Count)
        {
            m_Low[k_Item - k_Count - 1] = nextPosition;
            walk.emplace_back(k_Item - k_Count - 1, 0);
        }
        else
        {
            m_Position[k_Item] = nextPosition++;
        }
    }
    m_Units += k_Count;
    // Def positions per symbol, in layout order (sorted).
    std::vector<uint32_t> order(k_Count, k_None);
    for (uint32_t b = 0; b < k_Count; ++b)
    {
        if (m_Position[b] != k_None)
        {
            order[m_Position[b]] = b;
        }
    }
    for (const uint32_t k_B : order)
    {
        if (k_B == k_None)
        {
            continue;
        }
        defs.EachSymbol(k_B,
                        [&](int symbol)
                        {
                            ++m_Units;
                            auto& at = m_Positions[symbol];
                            if (at.empty() || at.back() != m_Position[k_B])
                            {
                                at.push_back(m_Position[k_B]);
                            }
                        });
    }
    // top = outermost loop; link_top = the outermost head reached through linked
    // loops.
    m_Top.assign(k_Count, k_None);
    m_LinkTop.assign(k_Count, k_None);
    for (uint32_t h = 0; h < k_Count; ++h)
    {
        if (!m_Head[h])
        {
            continue;
        }
        const uint32_t k_P = m_Parent[h];
        m_Top[h] = k_P == k_None ? h : m_Top[k_P];
        m_LinkTop[h] = k_P != k_None && Linked(graph, innermost, h, k_P) ? m_LinkTop[k_P] : h;
    }
    // Anticipated phis: per symbol and top-level loop T holding defs of it, the
    // innermost loop L holding all of them (ranges nest: the first loop up from
    // the first def's that spans the last); L's owner o != L -> o anticipates the
    // symbol's phi on its first run, so the handle the loop nest copies never
    // changes (inner heads then join into it).
    const auto k_LoopOf = [&](uint32_t at)
    {
        const uint32_t k_B = order[at];
        return m_Head[k_B] ? k_B : innermost[k_B];
    };
    for (const auto& [k_Symbol, k_At] : m_Positions)
    {
        for (size_t i = 0; i < k_At.size();)
        {
            const uint32_t k_First = k_LoopOf(k_At[i]);
            if (k_First == k_None)
            {
                ++i;
                continue;
            }
            const uint32_t k_Top = m_Top[k_First];
            size_t j = i;
            while (j + 1 < k_At.size() && k_At[j + 1] <= m_High[k_Top])
            {
                ++j;
            }
            uint32_t loop = k_First;
            while (m_High[loop] < k_At[j])
            {
                ++m_Units;
                loop = m_Parent[loop];
            }
            m_Owned[m_LinkTop[loop]].push_back(k_Symbol);
            i = j + 1;
        }
    }
    for (auto& [k_Head, symbols] : m_Owned)
    {
        std::sort(symbols.begin(), symbols.end());
    }
}

auto ShareForest::Owner(uint32_t h, int symbol) const -> uint32_t
{
    if (h >= m_Head.size() || !m_Head[h] || m_LinkTop[h] == h)
    {
        return h;
    }
    const auto k_Found = m_Positions.find(symbol);
    if (k_Found == m_Positions.end())
    {
        return h;
    }
    const uint32_t k_Inner = DefsIn(k_Found->second, h);
    if (k_Inner == 0 || k_Inner != DefsIn(k_Found->second, m_Top[h]))
    {
        return h;
    }
    return m_LinkTop[h];
}

auto ShareForest::Linked(const BorrowCfg::Forward& graph, const std::vector<uint32_t>& innermost, uint32_t h,
                         uint32_t p) -> bool
{
    const auto k_HeadSuccs = graph.BlockSuccessors(h);
    const auto k_OuterPreds = graph.BlockPredecessors(p);
    if (k_OuterPreds.size() != 2 || k_HeadSuccs.size() != 2)
    {
        return false;
    }
    const uint32_t k_Latch = k_OuterPreds[1].m_From;
    uint32_t at = k_HeadSuccs[1];
    for (;;)
    {
        ++m_Units;
        if (at >= innermost.size() || innermost[at] != p || m_Head[at])
        {
            return false;
        }
        if (at == k_Latch)
        {
            return true;
        }
        const auto k_Succs = graph.BlockSuccessors(at);
        if (k_Succs.size() != 1)
        {
            return false;
        }
        at = k_Succs[0];
    }
}

} // namespace Agni::BorrowInternal
