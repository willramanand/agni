#include "ir/OperandText.hpp"
#include "lowering/AggregateProof.hpp"
#include "lowering/Backend.hpp"
#include "lowering/LoopProof.hpp"
#include "lowering/RangeProof.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
auto Backend::Live(int symbol) -> std::string
{
    return "%live" + std::to_string(symbol);
}
auto Backend::LocalResource(int symbol, const Type& type) -> Backend::ResourceSlot
{
    const auto& local = m_Locals.at(symbol);
    return {Place(symbol), local.m_Live, type, local.m_Moved};
}
void Backend::MovedSlots(int symbol)
{
    if (!m_PartialMoves)
    {
        return;
    }
    auto first = std::lower_bound(m_PartialMoves->begin(), m_PartialMoves->end(), symbol,
                                  [](const auto& entry, int key)
                                  {
                                      return entry.first < key;
                                  });
    auto& local = m_Locals.at(symbol);
    local.m_Moved.clear();
    for (; first != m_PartialMoves->end() && first->first == symbol; ++first)
    {
        const auto& path = first->second;
        auto name = Live(symbol) + ".moved";
        for (const size_t k_Index : path)
        {
            name += "." + std::to_string(k_Index);
        }
        local.m_Moved.emplace_back(path, m_Fn.Flag(name));
    }
}
void Backend::ResetMoved(int symbol, const std::vector<size_t>& prefix)
{
    const auto k_Found = m_Locals.find(symbol);
    if (k_Found == m_Locals.end())
    {
        return;
    }
    for (const auto& [k_Path, k_Flag] : k_Found->second.m_Moved)
    {
        if (k_Path.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), k_Path.begin()))
        {
            m_Fn.Store(m_Fn.Boolean(false), k_Flag);
        }
    }
}
auto Backend::FieldChain(const Expr& place, int& symbol, std::vector<size_t>& path) -> bool
{
    path.clear();
    const Expr* at = &place;
    for (; at->m_Kind == Expr::Kind::Member; at = at->m_Args[0].Get())
    {
        path.push_back(at->m_FieldIndices[0]);
    }
    if (at->m_Kind != Expr::Kind::Name || !at->m_LinkName.Empty() || path.empty())
    {
        return false;
    }
    std::reverse(path.begin(), path.end());
    symbol = at->m_Symbol;
    return true;
}
void Backend::MovedOut(const Expr& place)
{
    if (!place.m_Type.NeedsCleanup())
    {
        return;
    }
    int symbol = -1;
    std::vector<size_t> path;
    if (!FieldChain(place, symbol, path))
    {
        m_Fn.Store(m_Fn.Boolean(false), m_Locals.at(place.m_Symbol).m_Live);
        return;
    }
    for (const auto& [k_Moved, k_Flag] : m_Locals.at(symbol).m_Moved)
    {
        if (k_Moved == path)
        {
            m_Fn.Store(m_Fn.Boolean(true), k_Flag);
            return;
        }
    }
    FailInternal("internal error: a partial move has no drop flag");
}
// Fields on a moved path are skipped by their flag; an aggregate above a moved field is
// dropped field by field in reverse declaration order, as its drop function would (no custom
// destructor: the checker rejects partial moves out of those, D110).
void Backend::PartialDrop(const Type& type, const Addr& pointer, std::vector<size_t>& prefix, const MovedFlags& moved)
{
    if (!type.NeedsCleanup())
    {
        return;
    }
    std::string skip;
    bool nested = false;
    for (const auto& [k_Path, k_Flag] : moved)
    {
        if (k_Path == prefix)
        {
            const auto k_Keep = Label();
            skip = Label();
            m_Fn.Br(m_Fn.Load(k_Flag), skip, k_Keep);
            Begin(k_Keep);
        }
        else if (k_Path.size() > prefix.size() && std::equal(prefix.begin(), prefix.end(), k_Path.begin()))
        {
            nested = true;
        }
    }
    if (!nested)
    {
        DropAt(type, pointer);
    }
    else
    {
        const auto& structure = *m_Program.m_Structures->at(type.m_Name);
        for (size_t field = structure.m_Fields.size(); field > 0; --field)
        {
            const auto& member = structure.m_Fields[field - 1];
            if (member.m_Type.NeedsCleanup())
            {
                prefix.push_back(field - 1);
                PartialDrop(member.m_Type, m_Fn.Field(pointer, field - 1), prefix, moved);
                prefix.pop_back();
            }
        }
    }
    if (!skip.empty())
    {
        Jump(skip);
        Begin(skip);
    }
}
void Backend::DropAt(const Type& type, const Addr& pointer)
{
    if (type.NeedsCleanup())
    {
        m_Fn.Call(m_Module.LookupCallee(DropName(type)), {Arg(pointer, m_Types)});
    }
}
void Backend::GuardedDrop(const ResourceSlot& resource)
{
    const auto k_Active = m_Fn.Load(resource.m_Flag);
    const auto k_Yes = Label();
    const auto k_End = Label();
    m_Fn.Br(k_Active, k_Yes, k_End);
    Begin(k_Yes);
    m_Fn.Store(m_Fn.Boolean(false), resource.m_Flag);
    if (resource.m_Moved.empty())
    {
        DropAt(resource.m_Type, resource.m_Pointer);
    }
    else
    {
        std::vector<size_t> prefix;
        PartialDrop(resource.m_Type, resource.m_Pointer, prefix, resource.m_Moved);
    }
    Jump(k_End);
    Begin(k_End);
}
// R4-4: the end of a destructuring `let`: the fields left in the hidden binding (the `..` rest)
// drop now, field by field; the struct destructor never runs (spec 6 destructuring).
void Backend::DestructuredDrop(int symbol, const Type& type)
{
    if (!type.NeedsCleanup())
    {
        return;
    }
    const auto k_Resource = LocalResource(symbol, type);
    const auto k_Active = m_Fn.Load(k_Resource.m_Flag);
    const auto k_Yes = Label();
    const auto k_End = Label();
    m_Fn.Br(k_Active, k_Yes, k_End);
    Begin(k_Yes);
    m_Fn.Store(m_Fn.Boolean(false), k_Resource.m_Flag);
    const auto& structure = *m_Program.m_Structures->at(type.m_Name);
    std::vector<size_t> prefix;
    for (size_t field = structure.m_Fields.size(); field > 0; --field)
    {
        const auto& member = structure.m_Fields[field - 1];
        if (member.m_Type.NeedsCleanup())
        {
            prefix.push_back(field - 1);
            PartialDrop(member.m_Type, m_Fn.Field(k_Resource.m_Pointer, field - 1), prefix, k_Resource.m_Moved);
            prefix.pop_back();
        }
    }
    Jump(k_End);
    Begin(k_End);
}
void Backend::CleanupAsyncLet(int symbol)
{
    auto& frame = *m_AsyncFrame;
    auto& al = frame.m_AsyncLets.at(symbol);
    const uint32_t k_ContId = frame.m_NextDeferCont++;
    const auto k_ContBb = Label();
    al.m_Continuations.push_back({k_ContId, k_ContBb});
    const auto k_RunBb = Label();
    const auto k_CheckReadyBb = Label();
    const auto k_StVal = m_Fn.Load(al.m_StateSlot);
    const auto k_IsRunning = m_Fn.Icmp(Pred::Eq, k_StVal, m_Fn.Integer(m_Types.I8(), "1"));
    m_Fn.Br(k_IsRunning, k_RunBb, k_CheckReadyBb);
    Begin(k_CheckReadyBb);
    const auto k_IsReady = m_Fn.Icmp(Pred::Eq, k_StVal, m_Fn.Integer(m_Types.I8(), "2"));
    m_Fn.Br(k_IsReady, k_RunBb, k_ContBb);
    Begin(k_RunBb);
    m_Fn.Store(m_Fn.Integer(m_Types.I32(), std::to_string(k_ContId)), frame.m_DeferCont);
    Jump(al.m_DrainEntry);
    Begin(k_ContBb);
}
void Backend::CleanupFrom(size_t depth)
{
    for (size_t i = m_Scopes.size(); i > depth; --i)
    {
        for (size_t j = m_Scopes[i - 1].size(); j-- > 0;)
        {
            const auto k_Action = m_Scopes[i - 1][j];
            if (k_Action.m_AsyncLetSymbol >= 0)
            {
                CleanupAsyncLet(k_Action.m_AsyncLetSymbol);
            }
            else if (k_Action.m_Deferred)
            {
                CleanupDeferred(*k_Action.m_Deferred);
            }
            else
            {
                GuardedDrop(k_Action.m_Resource);
            }
        }
    }
}
void Backend::CleanupDeferred(const Stmt& st)
{
    const auto& deferred = m_DeferredCalls.at(&st);
    if (m_AsyncFrame && IsAsyncDefer(st))
    {
        auto& frame = *m_AsyncFrame;
        auto [it, inserted] = frame.m_AsyncDeferIndex.emplace(&st, frame.m_AsyncDeferOrder.size());
        if (inserted)
        {
            frame.m_AsyncDeferOrder.push_back({&st, Label(), {}});
        }
        auto& target = frame.m_AsyncDeferOrder[it->second];
        const uint32_t k_ContId = frame.m_NextDeferCont++;
        const auto k_ContBb = Label();
        target.m_Continuations.push_back({k_ContId, k_ContBb});
        const auto k_RunBb = Label();
        const auto k_Active = m_Fn.Load(deferred.m_Flag);
        m_Fn.Br(k_Active, k_RunBb, k_ContBb);
        Begin(k_RunBb);
        m_Fn.Store(m_Fn.Integer(m_Types.I32(), std::to_string(k_ContId)), frame.m_DeferCont);
        Jump(target.m_EntryLabel);
        Begin(k_ContBb);
        return;
    }
    const auto k_Active = m_Fn.Load(deferred.m_Flag);
    const auto k_Yes = Label();
    const auto k_End = Label();
    m_Fn.Br(k_Active, k_Yes, k_End);
    Begin(k_Yes);
    m_Fn.Store(m_Fn.Boolean(false), deferred.m_Flag);
    if (st.m_Body)
    {
        auto savedTemps = std::move(m_OwnedTemporaries);
        auto savedPending = std::move(m_PendingTemporaries);
        auto savedMatches = std::move(m_Matches);
        std::unordered_set<int> savedLocalKeys;
        savedLocalKeys.reserve(m_Locals.size());
        for (const auto& [k_Sym, k_Local] : m_Locals)
        {
            savedLocalKeys.insert(k_Sym);
        }
        m_OwnedTemporaries.clear();
        m_PendingTemporaries.clear();
        m_Matches.clear();
        m_Scopes.emplace_back();
        Statement(*st.m_Body);
        if (!m_Fn.Ended())
        {
            CleanupFrom(m_Scopes.size() - 1);
            Jump(k_End);
        }
        else
        {
            m_Fn.SetEnded(false);
        }
        m_Scopes.pop_back();
        std::erase_if(m_Locals,
                      [&](const auto& entry)
                      {
                          return !savedLocalKeys.contains(entry.first);
                      });
        m_Matches = std::move(savedMatches);
        m_OwnedTemporaries = std::move(savedTemps);
        m_PendingTemporaries = std::move(savedPending);
    }
    else if (!m_Fn.Ended())
    {
        Jump(k_End);
    }
    else
    {
        m_Fn.SetEnded(false);
    }
    Begin(k_End);
}
void Backend::FlushTemporaries()
{
    for (auto action = m_PendingTemporaries.rbegin(); action != m_PendingTemporaries.rend(); ++action)
    {
        GuardedDrop(*action);
    }
    m_PendingTemporaries.clear();
}
void Backend::Consume(const Expr& e)
{
    if (!e.m_Type.NeedsCleanup())
    {
        return;
    }
    if (e.m_Kind == Expr::Kind::Temporary)
    {
        m_Fn.Store(m_Fn.Boolean(false), m_Locals.at(e.m_Symbol).m_Live);
    }
    else
    {
        if (e.m_IsPlace)
        {
            FailInternal("internal error: unchecked resource copy reached lowering");
            return;
        }
        m_Fn.Store(m_Fn.Boolean(false), OwnedTemporary(e).m_Flag);
    }
}
void Backend::LocalSlot(int symbol, const Type& type)
{
    if (AsyncLocal(symbol))
    {
        if (type.NeedsCleanup())
        {
            MovedSlots(symbol);
        }
        return;
    }
    if (m_Locals.count(symbol) != 0)
    {
        return;
    }
    auto& local = m_Locals[symbol];
    // A generic R = void local holds nothing; a byte slot keeps the alloca sized (never read).
    // R9 step 4: an empty record, the shape of a void payload field (`task::Poll<void>`).
    local.m_Slot = m_Fn.StackSlot(SlotName(symbol), type.m_Name == "void" ? m_Types.Literal({}, false) : Ir(type));
    if (type.NeedsCleanup())
    {
        local.m_Live = m_Fn.Flag(Live(symbol));
        MovedSlots(symbol);
    }
}
// A local that dies within its statement (an `if let` or arm binding, a checker temporary): a
// memory value takes a pooled statement slot, so sibling statements share one; its drop flag
// stays its own.
void Backend::StatementLocal(int symbol, const Type& type)
{
    if (!Memory(type) || (m_AsyncFrame && m_AsyncFrame->m_Slots.contains(symbol)))
    {
        LocalSlot(symbol, type);
        return;
    }
    if (m_Locals.count(symbol) != 0)
    {
        return; // already active in the current emission (deferred bodies clear introduced locals)
    }
    auto& local = m_Locals[symbol];
    local.m_Slot = StatementSlot(type);
    if (type.NeedsCleanup())
    {
        local.m_Live = m_Fn.Flag(Live(symbol));
        MovedSlots(symbol);
    }
}
// The slot that keeps an owned (non-place) value droppable until it is consumed. A memory value
// takes a statement slot: it is consumed or dropped with the statement's pending temporaries. A
// defer's result (`pooled` false) keeps its own slot, since every exit re-emits the call.
auto Backend::OwnedTemporary(const Expr& e, bool pooled) -> const Backend::ResourceSlot&
{
    auto found = m_OwnedTemporaries.find(&e);
    if (found == m_OwnedTemporaries.end())
    {
        const auto k_Id = std::to_string(m_OwnedTemporaryId++);
        ResourceSlot resource{{}, {}, e.m_Type};
        if (pooled && Memory(e.m_Type))
        {
            resource.m_Pointer = StatementSlot(e.m_Type);
        }
        else
        {
            resource.m_Pointer = m_Fn.StackSlot("%ot" + k_Id, Ir(e.m_Type));
        }
        resource.m_Flag = m_Fn.Flag("%otlive" + k_Id);
        found = m_OwnedTemporaries.emplace(&e, std::move(resource)).first;
    }
    return found->second;
}
// Evaluates `e` for its effects; a memory value lands in a scratch slot or owned temporary.
void Backend::Discard(const Expr& e)
{
    if (Memory(e.m_Type))
    {
        View(e);
    }
    else
    {
        Expression(e);
    }
}
// Scratch copies never outlive their statement: bindings, assignments, `if let` and match arms
// copy out of them, and borrowed rvalues live in Temporary slots instead. Statement slots die
// with their statement too: an `if let` or arm binding's scope closes inside it, a match
// scrutinee is copied out of or dropped in its arms, and a checker temporary is dropped with the
// statement's pending temporaries (the checker rejects retaining a reference into one). Slots
// taken by an enclosing statement (a match scrutinee, an `if` condition) stay taken while its
// body runs.
namespace
{
auto ReturnedNrvoSymbol(const Expr& e) -> int
{
    if (e.m_Kind == Expr::Kind::Name && e.m_LinkName.Empty() && e.m_Symbol >= 0)
    {
        return e.m_Symbol;
    }
    if (e.m_Kind == Expr::Kind::Move && !e.m_Args.empty() && e.m_Args[0] && e.m_Args[0]->m_Kind == Expr::Kind::Name &&
        e.m_Args[0]->m_LinkName.Empty() && e.m_Args[0]->m_Symbol >= 0)
    {
        return e.m_Args[0]->m_Symbol;
    }
    return -1;
}

auto StmtSafeForDualLoop(const Stmt& st) -> bool;

auto ExprSafeForDualLoop(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Match || e.m_Kind == Expr::Kind::Await)
    {
        return false;
    }
    if (e.m_Kind == Expr::Kind::Temporary || e.m_Type.NeedsCleanup())
    {
        return false;
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg && !ExprSafeForDualLoop(*arg))
        {
            return false;
        }
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (arm->m_Guard && !ExprSafeForDualLoop(*arm->m_Guard))
        {
            return false;
        }
        if (arm->m_Expr && !ExprSafeForDualLoop(*arm->m_Expr))
        {
            return false;
        }
        if (arm->m_Body && !StmtSafeForDualLoop(*arm->m_Body))
        {
            return false;
        }
    }
    if (e.m_Count && !ExprSafeForDualLoop(*e.m_Count))
    {
        return false;
    }
    return true;
}

auto StmtSafeForDualLoop(const Stmt& st) -> bool
{
    if (st.m_Kind == Stmt::Kind::Defer || st.m_Kind == Stmt::Kind::Match || st.m_Kind == Stmt::Kind::IfLet ||
        st.m_DestructureEnd)
    {
        return false;
    }
    if (st.m_Kind == Stmt::Kind::Binding && st.m_Type.NeedsCleanup())
    {
        return false;
    }
    if (st.m_Expr && !ExprSafeForDualLoop(*st.m_Expr))
    {
        return false;
    }
    if (st.m_Condition && !ExprSafeForDualLoop(*st.m_Condition))
    {
        return false;
    }
    if (st.m_Place && !ExprSafeForDualLoop(*st.m_Place))
    {
        return false;
    }
    for (const auto& child : st.m_Statements)
    {
        if (child && !StmtSafeForDualLoop(*child))
        {
            return false;
        }
    }
    if (st.m_Body && !StmtSafeForDualLoop(*st.m_Body))
    {
        return false;
    }
    if (st.m_Otherwise && !StmtSafeForDualLoop(*st.m_Otherwise))
    {
        return false;
    }
    if (st.m_Init && !StmtSafeForDualLoop(*st.m_Init))
    {
        return false;
    }
    if (st.m_Increment && !StmtSafeForDualLoop(*st.m_Increment))
    {
        return false;
    }
    return true;
}

auto AlwaysPresentOptional(const Expr& cond) -> bool
{
    return cond.m_Kind == Expr::Kind::Present && !cond.m_Type.Reference() && cond.m_Args.size() == 1 &&
           cond.m_Args[0] &&
           !(cond.m_Args[0]->m_Kind == Expr::Kind::PointerMethod &&
             (cond.m_Args[0]->m_Text == "with_exposed_provenance" || cond.m_Args[0]->m_Text == "without_provenance"));
}

auto ConstBool(const Expr& e) -> std::optional<bool>
{
    if (e.m_Kind == Expr::Kind::Boolean)
    {
        if (e.m_Constant)
        {
            return *e.m_Constant != 0;
        }
        return e.m_Text == "true";
    }
    if (e.m_Constant && e.m_Type.m_Name == "bool")
    {
        return *e.m_Constant != 0;
    }
    if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "!" && e.m_Args.size() == 1 && e.m_Args[0])
    {
        if (auto inner = ConstBool(*e.m_Args[0]))
        {
            return !*inner;
        }
        return std::nullopt;
    }
    if (e.m_Kind == Expr::Kind::Binary && (e.m_Text == "&&" || e.m_Text == "||") && e.m_Args.size() == 2 &&
        e.m_Args[0] && e.m_Args[1])
    {
        const auto k_A = ConstBool(*e.m_Args[0]);
        const auto k_B = ConstBool(*e.m_Args[1]);
        if (k_A && k_B)
        {
            return e.m_Text == "&&" ? (*k_A && *k_B) : (*k_A || *k_B);
        }
    }
    return std::nullopt;
}
} // namespace

void Backend::Statement(const Stmt& st)
{
    if (m_Fn.Ended() || HasFailure())
    {
        return;
    }
    const auto k_Mark = m_TakenScratch.size();
    const auto k_SlotMark = m_StatementSlots.size();
    const DebugRestore k_At(*this, st.m_Span.m_Start);
    LowerStatement(st);
    ReleaseScratch(k_Mark);
    ReleaseStatementSlots(k_SlotMark);
}
void Backend::LowerStatement(const Stmt& st)
{
    switch (st.m_Kind)
    {
    case Stmt::Kind::Block:
    {
        // H1.1: one lexical block per body; its cleanup / defer runs at the closing brace.
        const bool k_Scoped = Debug() && st.m_Span.m_End > st.m_Span.m_Start;
        if (k_Scoped)
        {
            const auto [k_Line, k_Column] = m_Source->Position(st.m_Span.m_Start);
            m_Sink.ScopeOpen(k_Line, k_Column);
        }
        m_Scopes.emplace_back();
        for (const auto& child : st.m_Statements)
        {
            Statement(*child);
        }
        if (!m_Fn.Ended())
        {
            if (k_Scoped)
            {
                LocateAt(st.m_Span.m_End - 1);
            }
            CleanupFrom(m_Scopes.size() - 1);
        }
        m_Scopes.pop_back();
        if (k_Scoped)
        {
            m_Sink.ScopeClose();
        }
        break;
    }
    case Stmt::Kind::Binding:
    {
        if (m_AsyncFrame && st.m_AsyncLet)
        {
            InitAsyncLet(st);
            break;
        }
        if (m_AsyncFrame && st.m_Expr && st.m_Expr->m_Kind == Expr::Kind::Await)
        {
            AwaitBinding(st); // R9 step 4: one suspension point
            break;
        }
        const bool k_FirstEmit = m_Locals.count(st.m_Symbol) == 0;
        const bool k_UseNrvo = m_SafeOpt.m_Aggregate && m_NrvoSymbol >= 0 && st.m_Symbol == m_NrvoSymbol &&
                               m_ResultIndirect && !AsyncLocal(st.m_Symbol);
        if (k_UseNrvo)
        {
            m_Locals[st.m_Symbol].m_Slot = m_ResultSlot;
        }
        else
        {
            LocalSlot(st.m_Symbol, st.m_Type);
        }
        const auto& local = m_Locals.at(st.m_Symbol);
        if (Debug() && k_FirstEmit)
        {
            DebugVariable(st.m_Name, st.m_Span.m_Start, st.m_Type, local.m_Slot.m_Ptr, 0);
        }
        if (!st.m_Expr)
        {
            // D1121: set by the `if` statement that follows (the statement form of its `if`
            // initializer); it owns nothing until an arm assigns it.
            if (st.m_Type.NeedsCleanup())
            {
                m_Fn.Store(m_Fn.Boolean(false), local.m_Live);
                ResetMoved(st.m_Symbol);
                m_Scopes.back().emplace_back(LocalResource(st.m_Symbol, st.m_Type));
            }
            break;
        }
        if (Memory(st.m_Type))
        {
            Into(*st.m_Expr, local.m_Slot);
        }
        else if (st.m_Type.m_Name == "void")
        {
            // A generic `let r = f();` instantiated with R = void (`thread::scope` over a void
            // body): the call runs, nothing is stored.
            Expression(*st.m_Expr);
        }
        else
        {
            m_Fn.Store(Expression(*st.m_Expr), local.m_Slot);
        }
        Consume(*st.m_Expr);
        if (st.m_Type.NeedsCleanup())
        {
            m_Fn.Store(m_Fn.Boolean(true), local.m_Live);
            ResetMoved(st.m_Symbol);
            m_Scopes.back().emplace_back(LocalResource(st.m_Symbol, st.m_Type));
        }
        FlushTemporaries();
        break;
    }
    case Stmt::Kind::Assign:
    {
        // c7 slice 4: `a[i] = v` through `a.index_mut(i)` runs `v` before the place (the borrow
        // engine's order), so the `&mut a` loan starts after the operands are computed.
        const bool k_Late = st.m_ValueFirst;
        Addr target;
        bool placed = false;
        if (!k_Late)
        {
            target = Address(*st.m_Place);
            placed = true;
        }
        Value value;
        Addr built;
        const bool k_InMemory = Memory(st.m_Type);
        // R4c c7: `a op= b` on a user type is `a = a.op(b)`; its PlaceValue reads `target`.
        const bool k_OperatorCall = st.m_Op != "=" && st.m_Expr->m_Kind != Expr::Kind::Binary;
        const std::optional<Addr> k_Outer = std::exchange(m_CompoundPlace, std::nullopt);
        const Expr* outerLate = std::exchange(m_CompoundLate, nullptr);
        if (k_OperatorCall)
        {
            if (k_Late)
            {
                m_CompoundLate = st.m_Place.Get(); // taken when the call reads the old value
            }
            else
            {
                m_CompoundPlace = target;
            }
        }
        if (k_InMemory && m_SafeOpt.m_Aggregate && m_CurrentFunction &&
            CanAssignDirectlyInPlace(st, *m_CurrentFunction))
        {
            Into(*st.m_Expr, target);
            Consume(*st.m_Expr);
            m_CompoundPlace = k_Outer;
            m_CompoundLate = outerLate;
            FlushTemporaries();
            break;
        }
        if (k_InMemory)
        {
            // The target is live and may be read by the right side (`p = P{a: p.b, b: p.a}`).
            built = Scratch(st.m_Type);
            Into(*st.m_Expr, built);
        }
        else if (st.m_Op == "=" || k_OperatorCall)
        {
            value = Expression(*st.m_Expr);
        }
        else if (k_Late)
        {
            const auto k_Rhs = Expression(*st.m_Expr->m_Args[1]);
            target = Address(*st.m_Place);
            placed = true;
            const auto k_Old = m_Fn.Load(target);
            value = Arithmetic(*st.m_Expr, k_Old, k_Rhs);
        }
        else
        {
            const auto k_Old = m_Fn.Load(target);
            const auto k_Rhs = Expression(*st.m_Expr->m_Args[1]);
            value = Arithmetic(*st.m_Expr, k_Old, k_Rhs);
        }
        if (!placed)
        {
            // The right side ran; the place's address is next (or the call already took it).
            target = k_Late && k_OperatorCall && m_CompoundPlace ? *m_CompoundPlace : Address(*st.m_Place);
        }
        m_CompoundPlace = k_Outer;
        m_CompoundLate = outerLate;
        if (st.m_Type.NeedsCleanup())
        {
            int symbol = -1;
            std::vector<size_t> path;
            if (st.m_Place->m_Kind == Expr::Kind::Name)
            {
                const auto k_Resource = LocalResource(st.m_Place->m_Symbol, st.m_Type);
                GuardedDrop(k_Resource);
                m_Fn.Store(m_Fn.Boolean(true), k_Resource.m_Flag);
                ResetMoved(st.m_Place->m_Symbol);
            }
            else if (FieldChain(*st.m_Place, symbol, path) && !m_Locals.at(symbol).m_Moved.empty())
            {
                // D110: the old field value may be (partly) moved out; it is whole again after.
                const auto k_Moved = m_Locals.at(symbol).m_Moved;
                PartialDrop(st.m_Type, target, path, k_Moved);
                ResetMoved(symbol, path);
            }
            else
            {
                DropAt(st.m_Type, target);
            }
            Consume(*st.m_Expr);
        }
        if (k_InMemory)
        {
            Copy(target, built);
        }
        else
        {
            BitRange(value, target, st.m_Expr->m_Span);
            m_Fn.Store(value, target);
        }
        FlushTemporaries();
        break;
    }
    case Stmt::Kind::Expression:
    case Stmt::Kind::Discard:
        if (st.m_DestructureEnd)
        {
            DestructuredDrop(st.m_Expr->m_Symbol, st.m_Expr->m_Type);
            break;
        }
        Discard(*st.m_Expr);
        if (st.m_Kind == Stmt::Kind::Expression && st.m_Expr->m_Kind == Expr::Kind::Call && st.m_Expr->m_Terminates)
        {
            // H2.1d: a `never` call does not come back: no temporaries, cleanup or defers run, so
            // the argument temporaries are dropped from the list, not flushed.
            m_PendingTemporaries.clear();
            m_Fn.Unreachable();
            m_Fn.SetEnded(true);
            break;
        }
        FlushTemporaries();
        break;
    case Stmt::Kind::Match:
        Discard(*st.m_Expr);
        if (!m_Fn.Ended())
        {
            FlushTemporaries();
        }
        break;
    case Stmt::Kind::Defer:
    {
        auto found = m_DeferredCalls.find(&st);
        if (found == m_DeferredCalls.end())
        {
            Addr flag;
            if (m_AsyncFrame)
            {
                if (const auto k_Df = m_AsyncFrame->m_DeferFlags.find(&st); k_Df != m_AsyncFrame->m_DeferFlags.end())
                {
                    flag = k_Df->second;
                }
            }
            if (!flag.m_Ptr)
            {
                const auto k_Name = "%defer" + std::to_string(m_DeferredCalls.size());
                flag = m_Fn.Flag(k_Name + ".live");
            }
            DeferredSlot slots{flag, {}, {}};
            found = m_DeferredCalls.emplace(&st, std::move(slots)).first;
        }
        m_Fn.Store(m_Fn.Boolean(true), found->second.m_Flag);
        m_Scopes.back().emplace_back(&st);
        break;
    }
    case Stmt::Kind::Return:
    {
        if (st.m_Expr && st.m_Expr->m_Kind == Expr::Kind::Match && st.m_Expr->m_Terminates)
        {
            // Every arm leaves. Lower the branches directly, since there is
            // no joined scalar to read or aggregate to copy into a result slot.
            const ValueScope k_ValueScope(m_RawPlace);
            const DebugRestore k_AtMatch(*this, st.m_Expr->m_Span.m_Start);
            Matching(*st.m_Expr);
            if (!m_Fn.Ended() && !HasFailure())
            {
                FailInternal("internal error: terminating return match fell through");
                break;
            }
            // matching restores its pre-arm temporary list for a possible join.
            // Each returning arm already emitted its own cleanup. No join exists.
            m_PendingTemporaries.clear();
            break;
        }
        if (m_AsyncFrame)
        {
            AsyncReturnStatement(st); // R9 step 4: completes the operation
            m_Fn.SetEnded(true);
            break;
        }
        if (st.m_Expr && (Memory(st.m_Expr->m_Type) || m_ResultIndirect))
        {
            const bool k_NrvoReturn = m_SafeOpt.m_Aggregate && m_NrvoSymbol >= 0 && m_ResultIndirect &&
                                      ReturnedNrvoSymbol(*st.m_Expr) == m_NrvoSymbol &&
                                      m_Locals.count(m_NrvoSymbol) != 0 &&
                                      m_Locals.at(m_NrvoSymbol).m_Slot.m_Ptr == m_ResultSlot.m_Ptr;
            if (!k_NrvoReturn)
            {
                Into(*st.m_Expr, m_ResultSlot);
            }
            Consume(*st.m_Expr);
            FinishReturn();
        }
        else if (st.m_Expr && m_CResult.m_Kind == CPass::Kind::Coerce)
        {
            // R6a.6: a Win64 `i128` C result leaves through `%retslot` as `<2 x i64>`.
            m_Fn.Store(Expression(*st.m_Expr), m_ResultSlot);
            Consume(*st.m_Expr);
            FinishReturn();
        }
        else if (st.m_Expr)
        {
            const auto k_Value = Expression(*st.m_Expr);
            Consume(*st.m_Expr);
            FlushTemporaries();
            CleanupFrom(0);
            if (st.m_Expr->m_Type.m_Name == "void")
            {
                m_Fn.Ret();
            }
            else
            {
                m_Fn.Ret(k_Value);
            }
        }
        else
        {
            FlushTemporaries();
            CleanupFrom(0);
            m_Fn.Ret();
        }
        m_Fn.SetEnded(true);
        break;
    }
    case Stmt::Kind::If:
    case Stmt::Kind::IfLet:
    {
        // D-GX.91: constant-condition `if` / `if let` lowers only the taken arm at every opt level.
        if (st.m_Kind == Stmt::Kind::If && st.m_Condition)
        {
            if (const auto k_Taken = ConstBool(*st.m_Condition))
            {
                if (*k_Taken)
                {
                    Statement(*st.m_Body);
                }
                else if (st.m_Otherwise)
                {
                    Statement(*st.m_Otherwise);
                }
                break;
            }
        }
        if (st.m_Kind == Stmt::Kind::IfLet && st.m_Condition && st.m_Condition->m_Kind == Expr::Kind::Null)
        {
            if (st.m_Otherwise)
            {
                Statement(*st.m_Otherwise);
            }
            break;
        }
        if (st.m_Kind == Stmt::Kind::IfLet && st.m_Condition && AlwaysPresentOptional(*st.m_Condition))
        {
            StatementLocal(st.m_Symbol, st.m_Type);
            if (Memory(st.m_Type))
            {
                Into(*st.m_Condition->m_Args[0], Place(st.m_Symbol));
            }
            else
            {
                m_Fn.Store(Expression(*st.m_Condition->m_Args[0]), Place(st.m_Symbol));
            }
            Consume(*st.m_Condition->m_Args[0]);
            FlushTemporaries();
            m_Scopes.emplace_back();
            if (Debug())
            {
                DebugVariable(st.m_Name, st.m_Span.m_Start, st.m_Type, m_Locals.at(st.m_Symbol).m_Slot.m_Ptr, 0);
            }
            if (st.m_Type.NeedsCleanup())
            {
                auto resource = LocalResource(st.m_Symbol, st.m_Type);
                m_Fn.Store(m_Fn.Boolean(true), resource.m_Flag);
                ResetMoved(st.m_Symbol);
                m_Scopes.back().emplace_back(std::move(resource));
            }
            Statement(*st.m_Body);
            if (!m_Fn.Ended())
            {
                CleanupFrom(m_Scopes.size() - 1);
            }
            m_Scopes.pop_back();
            break;
        }
        if (st.m_Kind == Stmt::Kind::IfLet)
        {
            StatementLocal(st.m_Symbol, st.m_Type);
        }
        Value cond;
        if (st.m_Kind == Stmt::Kind::IfLet && st.m_Condition->m_Type.Reference())
        {
            // A borrowed scrutinee (`if let v = &o`) binds a reference to the payload in place.
            const auto& optionalType = *st.m_Condition->m_Type.m_Element;
            const auto k_Optional = Referent(*st.m_Condition, optionalType);
            cond = OptionalPresent(k_Optional, optionalType);
            m_Fn.Store(OptionalPayload(k_Optional, optionalType).Value(m_Types), Place(st.m_Symbol));
        }
        else if (st.m_Kind == Stmt::Kind::IfLet)
        {
            // The payload is copied before temporaries are flushed, present or not; it only
            // becomes live on the present edge.
            const auto k_Optional = View(*st.m_Condition);
            cond = OptionalPresent(k_Optional, st.m_Condition->m_Type);
            Transfer(Place(st.m_Symbol), OptionalPayload(k_Optional, st.m_Condition->m_Type), st.m_Type);
            Consume(*st.m_Condition);
        }
        else
        {
            cond = Expression(*st.m_Condition);
        }
        FlushTemporaries();
        const auto k_Yes = Label();
        const auto k_No = Label();
        const auto k_End = Label();
        m_Fn.Br(cond, k_Yes, k_No);
        Begin(k_Yes);
        m_Scopes.emplace_back();
        if (st.m_Kind == Stmt::Kind::IfLet)
        {
            if (Debug())
            {
                DebugVariable(st.m_Name, st.m_Span.m_Start, st.m_Type, m_Locals.at(st.m_Symbol).m_Slot.m_Ptr, 0);
            }
            if (st.m_Type.NeedsCleanup())
            {
                auto resource = LocalResource(st.m_Symbol, st.m_Type);
                m_Fn.Store(m_Fn.Boolean(true), resource.m_Flag);
                ResetMoved(st.m_Symbol);
                m_Scopes.back().emplace_back(std::move(resource));
            }
        }
        Statement(*st.m_Body);
        const bool k_A = m_Fn.Ended();
        if (!m_Fn.Ended())
        {
            CleanupFrom(m_Scopes.size() - 1);
        }
        m_Scopes.pop_back();
        Jump(k_End);
        Begin(k_No);
        if (st.m_Otherwise)
        {
            Statement(*st.m_Otherwise);
        }
        const bool k_B = m_Fn.Ended();
        Jump(k_End);
        if (k_A && k_B)
        {
            m_Fn.SetEnded(true);
        }
        else
        {
            Begin(k_End);
        }
        break;
    }
    case Stmt::Kind::While:
    case Stmt::Kind::For:
    {
        LoopInductionProof proof;
        LoopRangeProof rangeProof;
        if ((m_SafeOpt.m_Bounds || m_SafeOpt.m_Induction || m_SafeOpt.m_RangeProof) && m_CurrentFunction != nullptr &&
            !m_AsyncFrame)
        {
            proof = AnalyzeForWhileLoop(st, *m_CurrentFunction);
            if (m_SafeOpt.m_RangeProof && proof.m_Valid)
            {
                rangeProof = AnalyzeLoopRangeProof(st, *m_CurrentFunction, proof);
            }
            if (m_SafeOpt.m_Trace)
            {
                std::fprintf(stderr,
                             "[p08-loop] fn=%s valid=%d inc=%d primary=%zu guarded=%zu reject=%s range_valid=%d "
                             "range_static=%d range_max=%llu range_exprs=%zu range_reject=%s\n",
                             m_CurrentFunctionName.c_str(), proof.m_Valid ? 1 : 0, proof.m_IncrementNoOverflow ? 1 : 0,
                             proof.m_PrimarySafeContainers.size(), proof.m_GuardedSecondarySlices.size(),
                             proof.m_RejectReason.c_str(), rangeProof.m_Valid ? 1 : 0,
                             rangeProof.m_StaticallyProven ? 1 : 0,
                             static_cast<unsigned long long>(rangeProof.m_MaxSafeTripCount),
                             rangeProof.m_ProvenNoOverflowExprs.size(), rangeProof.m_RejectReason.c_str());
            }
        }
        m_Scopes.emplace_back();
        if (st.m_Init)
        {
            Statement(*st.m_Init);
        }
        const auto k_EmitLoop = [&](const std::string& exitLabel, bool enableBoundsElision,
                                    const std::vector<int>& extraSafeContainers, bool enableInductionElision,
                                    const std::unordered_set<const Expr*>* provenNoOverflow)
        {
            const auto k_Head = Label();
            const auto k_Body = Label();
            const auto k_Step = Label();
            Jump(k_Head);
            Begin(k_Head);
            const auto k_Cond = st.m_Condition ? Expression(*st.m_Condition) : m_Fn.Boolean(true);
            FlushTemporaries();
            m_Fn.Br(k_Cond, k_Body, exitLabel);
            Begin(k_Body);
            m_Loops.push_back({exitLabel, k_Step, nullptr, nullptr});
            m_LoopScopes.push_back(m_Scopes.size());
            const int k_SavedLoopIndex = m_ActiveLoopIndexSymbol;
            auto savedContainers = std::move(m_ProvenInBoundsContainers);
            auto savedNoOverflow = std::move(m_ProvenNoOverflowExprs);
            m_ProvenInBoundsContainers.clear();
            m_ProvenNoOverflowExprs.clear();
            if (enableBoundsElision)
            {
                m_ActiveLoopIndexSymbol = proof.m_IndexSymbol;
                for (const int k_Sym : proof.m_PrimarySafeContainers)
                {
                    m_ProvenInBoundsContainers.insert(k_Sym);
                }
                for (const int k_Sym : extraSafeContainers)
                {
                    m_ProvenInBoundsContainers.insert(k_Sym);
                }
            }
            else
            {
                m_ActiveLoopIndexSymbol = -1;
            }
            if (provenNoOverflow != nullptr)
            {
                m_ProvenNoOverflowExprs = *provenNoOverflow;
            }
            Statement(*st.m_Body);
            m_ActiveLoopIndexSymbol = k_SavedLoopIndex;
            m_ProvenInBoundsContainers = std::move(savedContainers);
            m_ProvenNoOverflowExprs = std::move(savedNoOverflow);
            Jump(k_Step);
            Begin(k_Step);
            m_Scopes.emplace_back();
            if (st.m_Increment)
            {
                const bool k_SavedElideInc = m_ElideCurrentIncrementOverflow;
                m_ElideCurrentIncrementOverflow = enableInductionElision && proof.m_IncrementNoOverflow;
                Statement(*st.m_Increment);
                m_ElideCurrentIncrementOverflow = k_SavedElideInc;
            }
            CleanupFrom(m_Scopes.size() - 1);
            m_Scopes.pop_back();
            Jump(k_Head);
            m_Loops.pop_back();
            m_LoopScopes.pop_back();
        };
        const auto k_Exit = Label();
        const bool k_NeedSecondaryGuard =
            m_SafeOpt.m_Bounds && proof.m_Valid && !proof.m_GuardedSecondarySlices.empty();
        const bool k_NeedRangeGuard = m_SafeOpt.m_RangeProof && rangeProof.m_Valid && rangeProof.m_NeedsTripCountGuard;
        const bool k_WantGuarded = (k_NeedSecondaryGuard || k_NeedRangeGuard) && proof.m_Valid &&
                                   proof.m_BoundExpr != nullptr && st.m_Body != nullptr &&
                                   Ir(proof.m_BoundExpr->m_Type) == m_Types.I64() && StmtSafeForDualLoop(*st.m_Body) &&
                                   (!st.m_Condition || ExprSafeForDualLoop(*st.m_Condition)) &&
                                   (!st.m_Increment || StmtSafeForDualLoop(*st.m_Increment));
        bool canGuard = k_WantGuarded;
        if (canGuard && k_NeedSecondaryGuard)
        {
            for (const int k_Sym : proof.m_GuardedSecondarySlices)
            {
                const auto k_Found = m_Locals.find(k_Sym);
                if (k_Found == m_Locals.end() || !k_Found->second.m_Slot.m_Ptr)
                {
                    canGuard = false;
                    break;
                }
                const auto& pointee = k_Found->second.m_Slot.m_Pointee;
                if (pointee != m_Types.SliceType() && pointee->m_Kind != IrTypeNode::Kind::Array)
                {
                    canGuard = false;
                    break;
                }
            }
        }
        if (canGuard)
        {
            const auto k_GuardMark = m_TakenScratch.size();
            const Value k_BoundVal = Expression(*proof.m_BoundExpr);
            Value allInBounds = m_Fn.Boolean(true);
            if (k_NeedSecondaryGuard)
            {
                for (const int k_Sym : proof.m_GuardedSecondarySlices)
                {
                    const Addr& slot = m_Locals.at(k_Sym).m_Slot;
                    const Value k_SliceLen =
                        slot.m_Pointee == m_Types.SliceType()
                            ? m_Fn.Load(m_Fn.Field(slot, 1))
                            : m_Fn.Integer(m_Types.I64(), std::to_string(slot.m_Pointee->m_Length));
                    allInBounds = m_Fn.Binary(BinOp::And, allInBounds, m_Fn.Icmp(Pred::Uge, k_SliceLen, k_BoundVal));
                }
            }
            if (k_NeedRangeGuard)
            {
                const Value k_MaxTrips = m_Fn.Integer(m_Types.I64(), std::to_string(rangeProof.m_MaxSafeTripCount));
                allInBounds = m_Fn.Binary(BinOp::And, allInBounds, m_Fn.Icmp(Pred::Ule, k_BoundVal, k_MaxTrips));
            }
            FlushTemporaries();
            ReleaseScratch(k_GuardMark);
            const auto k_FastEntry = Label();
            const auto k_SlowEntry = Label();
            m_Fn.Br(allInBounds, k_FastEntry, k_SlowEntry);
            Begin(k_FastEntry);
            k_EmitLoop(k_Exit, m_SafeOpt.m_Bounds,
                       k_NeedSecondaryGuard ? proof.m_GuardedSecondarySlices : std::vector<int>{},
                       m_SafeOpt.m_Induction && proof.m_IncrementNoOverflow,
                       rangeProof.m_Valid ? &rangeProof.m_ProvenNoOverflowExprs : nullptr);
            Begin(k_SlowEntry);
            k_EmitLoop(k_Exit, false, {}, m_SafeOpt.m_Induction && proof.m_IncrementNoOverflow, nullptr);
        }
        else
        {
            const bool k_EnableBounds = m_SafeOpt.m_Bounds && proof.m_Valid && !proof.m_PrimarySafeContainers.empty();
            const bool k_EnableInduction = m_SafeOpt.m_Induction && proof.m_IncrementNoOverflow;
            const auto* staticRange = (m_SafeOpt.m_RangeProof && rangeProof.m_Valid && rangeProof.m_StaticallyProven)
                                          ? &rangeProof.m_ProvenNoOverflowExprs
                                          : nullptr;
            k_EmitLoop(k_Exit, k_EnableBounds, {}, k_EnableInduction, staticRange);
        }
        Begin(k_Exit);
        CleanupFrom(m_Scopes.size() - 1);
        m_Scopes.pop_back();
        break;
    }
    case Stmt::Kind::ConstFor:
    {
        bool exitUsed = false;
        const std::string k_Exit = Label();
        for (size_t i = 0; i < st.m_Statements.size(); ++i)
        {
            const bool k_Last = i + 1 == st.m_Statements.size();
            bool nextUsed = false;
            const std::string k_Next = k_Last ? k_Exit : Label();
            m_Loops.push_back({k_Exit, k_Next, &exitUsed, k_Last ? &exitUsed : &nextUsed});
            m_LoopScopes.push_back(m_Scopes.size());
            Statement(*st.m_Statements[i]);
            m_Loops.pop_back();
            m_LoopScopes.pop_back();
            if (k_Last)
            {
                break;
            }
            if (m_Fn.Ended())
            {
                if (!nextUsed)
                {
                    break;
                }
                Begin(k_Next);
            }
            else if (nextUsed)
            {
                Jump(k_Next);
                Begin(k_Next);
            }
        }
        if (exitUsed)
        {
            if (m_Fn.Ended())
            {
                Begin(k_Exit);
            }
            else
            {
                Jump(k_Exit);
                Begin(k_Exit);
            }
        }
        break;
    }
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
    {
        // L5: a labeled jump leaves every scope inside its target loop (checker-resolved depth).
        const size_t k_Target = st.m_LoopDepth >= 0 ? static_cast<size_t>(st.m_LoopDepth) : m_Loops.size() - 1;
        FlushTemporaries();
        CleanupFrom(m_LoopScopes[k_Target]);
        const auto& loop = m_Loops[k_Target];
        if (st.m_Kind == Stmt::Kind::Break)
        {
            if (loop.m_ExitUsed)
            {
                *loop.m_ExitUsed = true;
            }
            Jump(loop.m_Exit);
        }
        else
        {
            if (loop.m_NextUsed)
            {
                *loop.m_NextUsed = true;
            }
            Jump(loop.m_Next);
        }
        break;
    }
    }
}
} // namespace Agni::Lowering
