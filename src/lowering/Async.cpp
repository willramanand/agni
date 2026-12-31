// R9 steps 4 + 6 (docs/history.md#async 2.1, D1057-D1061): an `async fn` lowers as two
// functions. The fn itself is the constructor: it moves its arguments into a zeroed operation
// frame (state 0) and returns it. `<f>$op.poll` runs the body as a state machine over that
// frame: every local the body binds lives in a frame field (with its drop flag beside it), so it
// survives a suspension; each `let x = await child;` (async_transform made every await one) is a
// resume state that polls the child and returns `pending` until it is ready. Dropping the frame
// at any state drops exactly the slots whose flags are set (drop_async_frame).
#include "language/LangItems.hpp"
#include "lowering/SourcePaths.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
namespace
{
void CollectDefersExpr(const Expr& e, std::vector<const Stmt*>& out, size_t depth);
void CollectDefersStmt(const Stmt& st, std::vector<const Stmt*>& out, size_t depth = 0);
void CollectDefersStmt(const Stmt& st, std::vector<const Stmt*>& out, size_t depth)
{
    if (st.m_Kind == Stmt::Kind::Defer)
    {
        if (depth == 0)
        {
            out.push_back(&st);
        }
        if (st.m_Body)
        {
            CollectDefersStmt(*st.m_Body, out, depth + 1);
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::IfLet)
    {
        if (st.m_Condition)
        {
            CollectDefersExpr(*st.m_Condition, out, depth);
        }
        if (st.m_Body)
        {
            CollectDefersStmt(*st.m_Body, out, depth);
        }
        if (st.m_Otherwise)
        {
            CollectDefersStmt(*st.m_Otherwise, out, depth);
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::Binding)
    {
        for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
        {
            if (*e)
            {
                CollectDefersExpr(**e, out, depth);
            }
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::If || st.m_Kind == Stmt::Kind::While || st.m_Kind == Stmt::Kind::For)
    {
        if (st.m_Init)
        {
            CollectDefersStmt(*st.m_Init, out, depth);
        }
        if (st.m_Kind == Stmt::Kind::If && st.m_Condition)
        {
            CollectDefersExpr(*st.m_Condition, out, depth);
        }
        if (st.m_Kind != Stmt::Kind::If)
        {
            for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
            {
                if (*e)
                {
                    CollectDefersExpr(**e, out, depth);
                }
            }
        }
        if (st.m_Body)
        {
            CollectDefersStmt(*st.m_Body, out, depth);
        }
        if (st.m_Otherwise)
        {
            CollectDefersStmt(*st.m_Otherwise, out, depth);
        }
        if (st.m_Increment)
        {
            CollectDefersStmt(*st.m_Increment, out, depth);
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::Assign)
    {
        for (const E* e : {&st.m_Expr, &st.m_Place})
        {
            if (*e)
            {
                CollectDefersExpr(**e, out, depth);
            }
        }
        return;
    }
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
    {
        if (*e)
        {
            CollectDefersExpr(**e, out, depth);
        }
    }
    for (const auto& inner : st.m_Statements)
    {
        if (inner)
        {
            CollectDefersStmt(*inner, out, depth);
        }
    }
    for (const S* branch : {&st.m_Init, &st.m_Body, &st.m_Otherwise, &st.m_Increment})
    {
        if (*branch)
        {
            CollectDefersStmt(**branch, out, depth);
        }
    }
}
void CollectDefersExpr(const Expr& e, std::vector<const Stmt*>& out, size_t depth)
{
    for (const auto& a : e.m_Args)
    {
        if (a)
        {
            CollectDefersExpr(*a, out, depth);
        }
    }
    if (e.m_UpdateBase)
    {
        CollectDefersExpr(*e.m_UpdateBase, out, depth);
    }
    for (const auto& arm : e.m_Arms)
    {
        if (arm->m_Guard)
        {
            CollectDefersExpr(*arm->m_Guard, out, depth);
        }
        if (arm->m_Body)
        {
            CollectDefersStmt(*arm->m_Body, out, depth);
        }
        if (arm->m_Expr)
        {
            CollectDefersExpr(*arm->m_Expr, out, depth);
        }
    }
}
} // namespace
auto Backend::LoweredResult(const Function& f) -> const Type&
{
    return f.m_AsyncOp ? f.m_AsyncOp->m_Type : f.m_Result;
}
auto Backend::IsAsyncDefer(const Stmt& st) -> bool
{
    if (st.m_Kind != Stmt::Kind::Defer || !st.m_Body)
    {
        return false;
    }
    const Stmt* inner = st.m_Body.Get();
    return inner->m_Kind != Stmt::Kind::Block && inner->m_Expr && inner->m_Expr->m_Kind == Expr::Kind::Await;
}
void Backend::LowerAsyncConstructor(const Function& f)
{
    // L10.10: `async fn main` and async closures reuse this constructor path uniformly
    // (0-param `main` produces a zeroed state-0 `main$op`; capturing closures store `$env`).
    const auto& op = *f.m_AsyncOp;
    const auto k_Out = m_ResultSlot ? m_ResultSlot : m_Fn.StackSlot("%opslot", Ir(op.m_Type));
    if (m_SafeOpt.m_Async)
    {
        // Zero only $state and active drop/control flags; payload slots are initialized
        // before any read (guarded by state machine + drop flags).
        m_Fn.Store(m_Fn.Integer(m_Types.I32(), "0"), m_Fn.Field(k_Out, 0));
        for (const auto& slot : op.m_AsyncSlots)
        {
            if (slot.m_Flag != SIZE_MAX)
            {
                m_Fn.Store(m_Fn.Boolean(false), m_Fn.Field(k_Out, slot.m_Flag));
            }
            else if (slot.m_Symbol == -1)
            {
                const auto& fname = op.m_Fields[slot.m_Value].m_Name;
                if (fname == "$defer_cont")
                {
                    m_Fn.Store(m_Fn.Integer(m_Types.I32(), "0"), m_Fn.Field(k_Out, slot.m_Value));
                }
                else if (fname.starts_with("$al_state$"))
                {
                    m_Fn.Store(m_Fn.Integer(m_Types.I8(), "0"), m_Fn.Field(k_Out, slot.m_Value));
                }
            }
        }
    }
    else
    {
        m_Fn.Memset0(k_Out); // state 0, every drop flag clear
    }
    if (!f.m_Parameters.empty())
    {
        for (const auto& slot : op.m_AsyncSlots)
        {
            if (slot.m_Symbol < 0)
            {
                continue;
            }
            const auto k_Parameter = std::find_if(f.m_Parameters.begin(), f.m_Parameters.end(),
                                                  [&](const Agni::Parameter& p)
                                                  {
                                                      return p.m_Symbol == slot.m_Symbol;
                                                  });
            if (k_Parameter == f.m_Parameters.end())
            {
                continue;
            }
            const auto& local = m_Locals.at(slot.m_Symbol);
            Copy(m_Fn.Field(k_Out, slot.m_Value), local.m_Slot);
            if (slot.m_Flag != SIZE_MAX)
            {
                // The frame owns the argument now: the constructor's own exit must not drop it.
                m_Fn.Store(m_Fn.Boolean(false), local.m_Live);
                m_Fn.Store(m_Fn.Boolean(true), m_Fn.Field(k_Out, slot.m_Flag));
            }
        }
    }
    CleanupFrom(0);
    if (m_ResultIndirect)
    {
        m_Fn.Ret();
    }
    else if (m_ResultSlot)
    {
        m_Fn.Ret(DirectResult());
    }
    else
    {
        m_Fn.Ret(m_Fn.Load(k_Out));
    }
}
void Backend::LowerAsyncPoll(const Function& p)
{
    const auto& f = *p.m_AsyncBody;
    const auto& op = *f.m_AsyncOp;
    m_CurrentResult = f.m_Result;
    m_PartialMoves = &f.m_PartialMoves;
    auto& frame = m_AsyncFrame.Emplace();
    frame.m_Body = &f;
    frame.m_Passing = Returning(p.m_Result);
    frame.m_Done = false;
    const auto k_Self = m_Fn.Load(m_Locals.at(p.m_Parameters[0].m_Symbol).m_Slot);
    frame.m_SelfSlot = m_Locals.at(p.m_Parameters[0].m_Symbol).m_Slot.m_Ptr;
    frame.m_OpType = op.m_Type;
    frame.m_Cx = m_Fn.Load(m_Locals.at(p.m_Parameters[1].m_Symbol).m_Slot);
    const auto k_Base = Addr::Assume(m_Types, k_Self, Ir(op.m_Type));
    // Every frame address is computed here, in the entry block, so it dominates each resume.
    std::vector<const Stmt*> defers;
    if (f.m_Body)
    {
        CollectDefersStmt(*f.m_Body, defers);
    }
    frame.m_State = m_Fn.Field(k_Base, 0);
    for (const auto& slot : op.m_AsyncSlots)
    {
        if (slot.m_Symbol == -1)
        {
            const auto& fname = op.m_Fields[slot.m_Value].m_Name;
            if (fname == "$defer_cont")
            {
                frame.m_DeferCont = m_Fn.Field(k_Base, slot.m_Value);
            }
            else if (fname == "$result")
            {
                frame.m_ResultBuf = m_Fn.Field(k_Base, slot.m_Value);
                if (slot.m_Flag != SIZE_MAX)
                {
                    frame.m_ResultLive = m_Fn.Field(k_Base, slot.m_Flag);
                }
            }
            else if (fname.starts_with("$al_state$"))
            {
                const int k_Sym = std::stoi(fname.substr(10));
                auto& al = frame.m_AsyncLets[k_Sym];
                al.m_Symbol = k_Sym;
                al.m_StateSlot = m_Fn.Field(k_Base, slot.m_Value);
                frame.m_AsyncLetOrder.push_back(k_Sym);
            }
            else if (fname.starts_with("$al_res$"))
            {
                const int k_Sym = std::stoi(fname.substr(8));
                auto& al = frame.m_AsyncLets[k_Sym];
                al.m_Symbol = k_Sym;
                al.m_OutType = op.m_Fields[slot.m_Value].m_Type;
                al.m_ResSlot = m_Fn.Field(k_Base, slot.m_Value);
                if (slot.m_Flag != SIZE_MAX)
                {
                    al.m_ResLive = m_Fn.Field(k_Base, slot.m_Flag);
                }
            }
            continue;
        }
        if (slot.m_Symbol <= -2 && slot.m_Flag != SIZE_MAX)
        {
            const size_t k_Idx = static_cast<size_t>(-2 - slot.m_Symbol);
            if (k_Idx < defers.size())
            {
                frame.m_DeferFlags.emplace(defers[k_Idx], m_Fn.Field(k_Base, slot.m_Flag));
            }
            continue;
        }
        if (slot.m_Symbol < 0)
        {
            continue;
        }
        Local local;
        local.m_Slot = m_Fn.Field(k_Base, slot.m_Value);
        frame.m_SlotFieldIndices[local.m_Slot.m_Ptr.m_P] = slot.m_Value;
        if (slot.m_Flag != SIZE_MAX)
        {
            local.m_Live = m_Fn.Field(k_Base, slot.m_Flag);
        }
        frame.m_Slots.emplace(slot.m_Symbol, local);
    }
    frame.m_PollSlot = m_ResultSlot ? m_ResultSlot : m_Fn.StackSlot("%pollslot", Ir(p.m_Result));
    const bool k_Empty = f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name == "void";
    frame.m_PollPayload = k_Empty ? Addr{} : m_Fn.Field(frame.m_PollSlot, 1, 0);
    m_ResultSlot = (!k_Empty && frame.m_ResultBuf.m_Ptr) ? frame.m_ResultBuf : frame.m_PollPayload;
    m_ResultIndirect = false;
    const auto k_Start = Label();
    const auto k_Invalid = Label();
    frame.m_Resumes.reserve(op.m_AsyncStates);
    std::vector<std::pair<Value, std::string>> cases;
    cases.reserve(op.m_AsyncStates + 1);
    cases.emplace_back(m_Fn.Integer(m_Types.I32(), "0"), k_Start);
    for (size_t k = 1; k <= op.m_AsyncStates; ++k)
    {
        frame.m_Resumes.push_back(Label());
        cases.emplace_back(m_Fn.Integer(m_Types.I32(), std::to_string(k)), frame.m_Resumes.back());
    }
    frame.m_Begun.assign(op.m_AsyncStates, false);
    m_Fn.Switch(m_Fn.Load(frame.m_State), k_Invalid, cases);
    // A poll after `ready` (or of a corrupted frame) is a contract violation (D1084).
    Begin(k_Invalid);
    Guard(m_Fn.Boolean(true), "P0012", f.m_Span);
    m_Fn.Unreachable();
    Begin(k_Start);
    for (size_t i = 0; i < f.m_Parameters.size(); ++i)
    {
        const auto& parameter = f.m_Parameters[i];
        const auto& local = m_Locals[parameter.m_Symbol] = frame.m_Slots.at(parameter.m_Symbol);
        if (Debug())
        {
            DebugVariable(parameter.m_Name, parameter.m_Span.m_Start, parameter.m_Type, local.m_Slot.m_Ptr, 0);
        }
        if (parameter.m_Type.NeedsCleanup())
        {
            MovedSlots(parameter.m_Symbol);
            m_Scopes.back().emplace_back(LocalResource(parameter.m_Symbol, parameter.m_Type));
        }
    }
    Statement(*f.m_Body);
    if (!m_Fn.Ended())
    {
        FinishReturn(); // falling off a void body completes the operation
    }
    EmitAsyncDefers();
    EmitAsyncLets();
    // A resume state the body never reached (an await after a `return`) is dead.
    for (size_t k = 0; k < frame.m_Resumes.size(); ++k)
    {
        if (!frame.m_Begun[k])
        {
            Begin(frame.m_Resumes[k]);
            m_Fn.Unreachable();
        }
    }
    m_AsyncFrame.Reset();
}
auto Backend::AsyncLocal(int symbol) -> bool
{
    if (!m_AsyncFrame)
    {
        return false;
    }
    const auto k_Found = m_AsyncFrame->m_Slots.find(symbol);
    if (k_Found == m_AsyncFrame->m_Slots.end())
    {
        return false;
    }
    m_Locals[symbol] = k_Found->second;
    return true;
}
void Backend::AsyncReturn()
{
    const auto& frame = *m_AsyncFrame;
    if (frame.m_Passing == Passing::Indirect)
    {
        m_Fn.Ret();
    }
    else if (frame.m_Passing == Passing::Direct)
    {
        const auto k_Saved = m_ResultSlot;
        m_ResultSlot = frame.m_PollSlot;
        m_Fn.Ret(DirectResult());
        m_ResultSlot = k_Saved;
    }
    else
    {
        m_Fn.Ret(m_Fn.Load(frame.m_PollSlot));
    }
    m_Fn.SetEnded(true);
}
void Backend::AsyncComplete()
{
    const auto& frame = *m_AsyncFrame;
    if (frame.m_ResultLive.m_Ptr)
    {
        m_Fn.Store(m_Fn.Boolean(true), frame.m_ResultLive);
    }
    FlushTemporaries();
    CleanupFrom(0);
    if (frame.m_ResultBuf.m_Ptr && frame.m_PollPayload.m_Ptr)
    {
        if (Memory(frame.m_Body->m_Result))
        {
            Copy(frame.m_PollPayload, frame.m_ResultBuf);
        }
        else
        {
            m_Fn.Store(m_Fn.Load(frame.m_ResultBuf), frame.m_PollPayload);
        }
        if (frame.m_ResultLive.m_Ptr)
        {
            m_Fn.Store(m_Fn.Boolean(false), frame.m_ResultLive);
        }
    }
    m_Fn.Store(m_Fn.Integer(m_Types.I32(), "0"), m_Fn.Field(frame.m_PollSlot, 0));
    m_Fn.Store(m_Fn.Integer(m_Types.I32(), std::to_string(Structure::k_AsyncDone)), frame.m_State);
    AsyncReturn();
}
void Backend::AsyncReturnStatement(const Stmt& st)
{
    if (st.m_Expr)
    {
        if (st.m_Expr->m_Type.m_Form == Type::Form::Named && st.m_Expr->m_Type.m_Name == "void")
        {
            Expression(*st.m_Expr);
        }
        else if (Memory(st.m_Expr->m_Type))
        {
            Into(*st.m_Expr, m_ResultSlot);
        }
        else
        {
            m_Fn.Store(Expression(*st.m_Expr), m_ResultSlot);
        }
        Consume(*st.m_Expr);
    }
    AsyncComplete();
}
void Backend::CallIntoSlot(const std::string& linkName, const std::vector<Arg>& args, const Addr& dest)
{
    const auto& targetFn = *m_Partition.m_Functions.at(linkName);
    const auto& callee = m_Module.LookupCallee(linkName);
    const auto k_Value = m_Fn.Call(callee, args, callee.m_Sret ? &dest : nullptr);
    if (!callee.m_Sret && k_Value &&
        (targetFn.m_Result.m_Form != Type::Form::Named || !(targetFn.m_Result.m_Name == "void")))
    {
        if (Returning(targetFn.m_Result) == Passing::Direct)
        {
            m_Fn.StoreLeaves(*k_Value, dest);
        }
        else
        {
            m_Fn.Store(*k_Value, dest);
        }
    }
}
void Backend::InitAsyncLet(const Stmt& st)
{
    auto& frame = *m_AsyncFrame;
    const bool k_FirstEmit = m_Locals.count(st.m_Symbol) == 0;
    LocalSlot(st.m_Symbol, st.m_Type);
    const auto& local = m_Locals.at(st.m_Symbol);
    if (Debug() && k_FirstEmit)
    {
        DebugVariable(st.m_Name, st.m_Span.m_Start, st.m_Type, local.m_Slot.m_Ptr, 0);
    }
    auto& al = frame.m_AsyncLets.at(st.m_Symbol);
    al.m_ChildType = st.m_Type;
    if (st.m_Condition)
    {
        al.m_OutType = st.m_Condition->m_Type;
        al.m_PollLink = st.m_Condition->m_LinkName;
        if (st.m_Condition->m_Args.size() >= 2)
        {
            al.m_CancelNewLink = st.m_Condition->m_Args[0]->m_LinkName;
            al.m_CancelScopeType = st.m_Condition->m_Args[0]->m_Type;
            al.m_CancelScopeLink = st.m_Condition->m_Args[1]->m_LinkName;
        }
    }
    if (al.m_DrainEntry.empty())
    {
        al.m_DrainEntry = Label();
    }
    if (Memory(st.m_Type))
    {
        Into(*st.m_Expr, local.m_Slot);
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
    }
    FlushTemporaries();
    m_Fn.Store(m_Fn.Integer(m_Types.I8(), "1"), al.m_StateSlot);
    m_Scopes.back().push_back(CleanupAction::ForAsyncLet(st.m_Symbol));
    PollAsyncLetStep(st.m_Symbol);
}
void Backend::PollAsyncLetStep(int symbol)
{
    auto& frame = *m_AsyncFrame;
    const auto& al = frame.m_AsyncLets.at(symbol);
    const auto k_Active = Label();
    const auto k_Ready = Label();
    const auto k_After = Label();
    const auto k_IsRunning = m_Fn.Icmp(Pred::Eq, m_Fn.Load(al.m_StateSlot), m_Fn.Integer(m_Types.I8(), "1"));
    m_Fn.Br(k_IsRunning, k_Active, k_After);
    Begin(k_Active);
    const auto& pollFn = *m_Partition.m_Functions.at(al.m_PollLink);
    const auto k_Polled = Scratch(pollFn.m_Result);
    const auto& childLocal = m_Locals.at(symbol);
    CallIntoSlot(al.m_PollLink, {Arg(childLocal.m_Slot.Value(m_Types)), Arg(frame.m_Cx)}, k_Polled);
    const auto k_IsReady = m_Fn.Icmp(Pred::Eq, m_Fn.Load(m_Fn.Field(k_Polled, 0)), m_Fn.Integer(m_Types.I32(), "0"));
    m_Fn.Br(k_IsReady, k_Ready, k_After);
    Begin(k_Ready);
    if (al.m_OutType.m_Form != Type::Form::Named || !(al.m_OutType.m_Name == "void"))
    {
        const auto k_Payload = m_Fn.Field(k_Polled, 1, 0);
        if (Memory(al.m_OutType))
        {
            Copy(al.m_ResSlot, k_Payload);
        }
        else
        {
            m_Fn.Store(m_Fn.Load(k_Payload), al.m_ResSlot);
        }
        if (al.m_OutType.NeedsCleanup() && al.m_ResLive.m_Ptr)
        {
            m_Fn.Store(m_Fn.Boolean(true), al.m_ResLive);
        }
    }
    if (al.m_ChildType.NeedsCleanup() && childLocal.m_Live.m_Ptr)
    {
        m_Fn.Store(m_Fn.Boolean(false), childLocal.m_Live);
        DropAt(al.m_ChildType, childLocal.m_Slot);
    }
    m_Fn.Store(m_Fn.Integer(m_Types.I8(), "2"), al.m_StateSlot);
    m_Fn.Jump(k_After);
    Begin(k_After);
}
void Backend::PollActiveAsyncLets(int skipSymbol)
{
    for (const auto& scope : m_Scopes)
    {
        for (const auto& action : scope)
        {
            if (action.m_AsyncLetSymbol >= 0 && action.m_AsyncLetSymbol != skipSymbol)
            {
                PollAsyncLetStep(action.m_AsyncLetSymbol);
            }
        }
    }
}
void Backend::AwaitBinding(const Stmt& st, bool shielded)
{
    auto& frame = *m_AsyncFrame;
    const auto& awaited = *st.m_Expr;
    const auto& operand = *awaited.m_Args[0];
    LocalSlot(st.m_Symbol, st.m_Type);
    int asyncLetSym = -1;
    if (operand.m_Kind == Expr::Kind::Move && !operand.m_Args.empty() &&
        operand.m_Args[0]->m_Kind == Expr::Kind::Name && frame.m_AsyncLets.contains(operand.m_Args[0]->m_Symbol))
    {
        asyncLetSym = operand.m_Args[0]->m_Symbol;
    }
    else if (operand.m_Kind == Expr::Kind::Name && frame.m_AsyncLets.contains(operand.m_Symbol))
    {
        asyncLetSym = operand.m_Symbol;
    }
    const bool k_IsAsyncLet = asyncLetSym >= 0;
    const auto& local = m_Locals.at(st.m_Symbol);
    std::string fastTake;
    std::string needPoll;
    std::string doneAwait;
    if (k_IsAsyncLet)
    {
        const auto& al = frame.m_AsyncLets.at(asyncLetSym);
        fastTake = Label();
        needPoll = Label();
        doneAwait = Label();
        const auto k_IsReady = m_Fn.Icmp(Pred::Eq, m_Fn.Load(al.m_StateSlot), m_Fn.Integer(m_Types.I8(), "2"));
        m_Fn.Br(k_IsReady, fastTake, needPoll);
        Begin(fastTake);
        m_Fn.Store(m_Fn.Integer(m_Types.I8(), "3"), al.m_StateSlot);
        if (st.m_Type.m_Form != Type::Form::Named || !(st.m_Type.m_Name == "void"))
        {
            if (Memory(st.m_Type))
            {
                Copy(local.m_Slot, al.m_ResSlot);
            }
            else
            {
                m_Fn.Store(m_Fn.Load(al.m_ResSlot), local.m_Slot);
            }
            if (al.m_ResLive.m_Ptr)
            {
                m_Fn.Store(m_Fn.Boolean(false), al.m_ResLive);
            }
        }
        m_Fn.Jump(doneAwait);
        Begin(needPoll);
    }
    const size_t k_K = ++frame.m_NextState;
    if (k_K > frame.m_Resumes.size())
    {
        FailInternal("internal error: more await states than the transform counted");
        return;
    }
    const bool k_Owned = !operand.m_IsPlace && !k_IsAsyncLet;
    if (k_Owned)
    {
        // The child operation lives in its frame slot until it is ready (or the frame drops).
        LocalSlot(awaited.m_Symbol, operand.m_Type);
        const auto& child = m_Locals.at(awaited.m_Symbol);
        Into(operand, child.m_Slot);
        Consume(operand);
        if (operand.m_Type.NeedsCleanup())
        {
            m_Fn.Store(m_Fn.Boolean(true), child.m_Live);
        }
        FlushTemporaries();
    }
    const auto& resume = frame.m_Resumes[k_K - 1];
    frame.m_Begun[k_K - 1] = true;
    m_Fn.Jump(resume);
    Begin(resume);
    if (m_Options.m_Debug == LoweringOptions::Debug::Full)
    {
        // A resume enters here from the dispatch switch, past every earlier declaration: the
        // frame locals declared so far are declared again (H1 rule: debuggable after a resume).
        const auto k_Replay = frame.m_Declared;
        for (const auto& variable : k_Replay)
        {
            const auto [k_Line, k_Column] = m_Source->Position(variable.m_At);
            m_Sink.DebugVariable(variable.m_Name, k_Line, k_Column, *DebugType(variable.m_Type), variable.m_Storage, 0,
                                 variable.m_DerefOffset);
        }
    }
    if (!shielded)
    {
        PollActiveAsyncLets(asyncLetSym);
    }
    const auto k_Child = k_IsAsyncLet ? m_Locals.at(asyncLetSym).m_Slot
                         : k_Owned    ? m_Locals.at(awaited.m_Symbol).m_Slot
                                      : Address(operand);
    const auto& pollFn = *m_Partition.m_Functions.at(awaited.m_LinkName);
    const auto k_Polled = Scratch(pollFn.m_Result);
    const Structure* cxStruct = shielded ? m_Program.LangStruct(LangItem::Context) : nullptr;
    size_t scopeIdx = SIZE_MAX;
    size_t shieldIdx = SIZE_MAX;
    Type scopeType;
    if (cxStruct)
    {
        for (size_t i = 0; i < cxStruct->m_Fields.size(); ++i)
        {
            if (cxStruct->m_Fields[i].m_Name == "scope")
            {
                scopeIdx = i;
                scopeType = cxStruct->m_Fields[i].m_Type;
            }
            else if (cxStruct->m_Fields[i].m_Name == "shielded_active")
            {
                shieldIdx = i;
            }
        }
    }
    const bool k_UseShield = shielded && cxStruct && scopeIdx != SIZE_MAX && shieldIdx != SIZE_MAX;
    Addr cxScope;
    Addr cxShield;
    Addr savedScope;
    Value prevShield;
    if (k_UseShield)
    {
        const Addr k_CxAddr = FrameCxAddr(*cxStruct);
        cxScope = m_Fn.Field(k_CxAddr, scopeIdx);
        cxShield = m_Fn.Field(k_CxAddr, shieldIdx);
        savedScope = Scratch(scopeType);
        Copy(savedScope, cxScope);
        m_Fn.Memset0(cxScope);
        prevShield = m_Fn.Load(cxShield);
        m_Fn.Store(m_Fn.Boolean(true), cxShield);
    }
    CallIntoSlot(awaited.m_LinkName, {Arg(k_Child.Value(m_Types)), Arg(frame.m_Cx)}, k_Polled);
    if (k_UseShield)
    {
        if (scopeType.NeedsCleanup())
        {
            DropAt(scopeType, cxScope);
        }
        Copy(cxScope, savedScope);
    }
    const auto k_Pending = m_Fn.Icmp(Pred::Eq, m_Fn.Load(m_Fn.Field(k_Polled, 0)), m_Fn.Integer(m_Types.I32(), "1"));
    const auto k_Suspend = Label();
    const auto k_Ready = Label();
    m_Fn.Br(k_Pending, k_Suspend, k_Ready);
    Begin(k_Suspend);
    if (k_UseShield)
    {
        m_Fn.Store(m_Fn.Boolean(true), cxShield);
    }
    m_Fn.Store(m_Fn.Integer(m_Types.I32(), std::to_string(k_K)), frame.m_State);
    m_Fn.Store(m_Fn.Integer(m_Types.I32(), "1"), m_Fn.Field(frame.m_PollSlot, 0));
    AsyncReturn();
    Begin(k_Ready);
    if (k_UseShield)
    {
        m_Fn.Store(prevShield, cxShield);
    }
    if (k_IsAsyncLet)
    {
        m_Fn.Store(m_Fn.Integer(m_Types.I8(), "3"), frame.m_AsyncLets.at(asyncLetSym).m_StateSlot);
    }
    if (st.m_Type.m_Form != Type::Form::Named || !(st.m_Type.m_Name == "void"))
    {
        const auto k_Payload = m_Fn.Field(k_Polled, 1, 0);
        if (Memory(st.m_Type))
        {
            Copy(local.m_Slot, k_Payload);
        }
        else
        {
            m_Fn.Store(m_Fn.Load(k_Payload), local.m_Slot);
        }
    }
    if (k_IsAsyncLet)
    {
        const auto& al = frame.m_AsyncLets.at(asyncLetSym);
        if (al.m_ChildType.NeedsCleanup())
        {
            const auto& childLocal = m_Locals.at(asyncLetSym);
            if (childLocal.m_Live.m_Ptr)
            {
                m_Fn.Store(m_Fn.Boolean(false), childLocal.m_Live);
            }
            DropAt(al.m_ChildType, childLocal.m_Slot);
        }
        m_Fn.Jump(doneAwait);
        Begin(doneAwait);
    }
    else if (k_Owned && operand.m_Type.NeedsCleanup())
    {
        const auto& done = m_Locals.at(awaited.m_Symbol);
        m_Fn.Store(m_Fn.Boolean(false), done.m_Live);
        DropAt(operand.m_Type, done.m_Slot);
    }
    if (Debug())
    {
        DebugVariable(st.m_Name, st.m_Span.m_Start, st.m_Type, local.m_Slot.m_Ptr, 0);
    }
    if (st.m_Type.NeedsCleanup())
    {
        m_Fn.Store(m_Fn.Boolean(true), local.m_Live);
        ResetMoved(st.m_Symbol);
        m_Scopes.back().emplace_back(LocalResource(st.m_Symbol, st.m_Type));
    }
    FlushTemporaries();
}
auto Backend::FrameCxAddr(const Structure& cxStruct) -> Addr
{
    return Addr::Assume(m_Types, m_AsyncFrame->m_Cx, Ir(cxStruct.m_Type));
}
void Backend::EmitAsyncDefers()
{
    const auto& frame = *m_AsyncFrame;
    for (const auto& target : frame.m_AsyncDeferOrder)
    {
        if (!target.m_DeferStmt || target.m_Continuations.empty())
        {
            continue;
        }
        const Stmt& st = *target.m_DeferStmt;
        const Stmt* inner = st.m_Body.Get();
        if (!inner || inner->m_Kind == Stmt::Kind::Block || !inner->m_Expr ||
            inner->m_Expr->m_Kind != Expr::Kind::Await)
        {
            continue;
        }
        Begin(target.m_EntryLabel);
        m_Fn.SetEnded(false);
        m_Fn.Store(m_Fn.Boolean(false), m_DeferredCalls.at(&st).m_Flag);
        auto savedTemps = std::move(m_OwnedTemporaries);
        auto savedPending = std::move(m_PendingTemporaries);
        m_OwnedTemporaries.clear();
        m_PendingTemporaries.clear();
        m_Scopes.emplace_back();
        AwaitBinding(*inner, true);
        if (!m_Fn.Ended())
        {
            CleanupFrom(m_Scopes.size() - 1);
        }
        else
        {
            m_Fn.SetEnded(false);
        }
        m_Scopes.pop_back();
        m_OwnedTemporaries = std::move(savedTemps);
        m_PendingTemporaries = std::move(savedPending);
        std::vector<std::pair<Value, std::string>> cases;
        cases.reserve(target.m_Continuations.size());
        for (const auto& cont : target.m_Continuations)
        {
            cases.emplace_back(m_Fn.Integer(m_Types.I32(), std::to_string(cont.m_Id)), cont.m_ContLabel);
        }
        const auto k_Bad = Label();
        m_Fn.Switch(m_Fn.Load(frame.m_DeferCont), k_Bad, cases);
        Begin(k_Bad);
        m_Fn.Unreachable();
    }
    m_Fn.SetEnded(true);
}
void Backend::EmitAsyncLets()
{
    auto& frame = *m_AsyncFrame;
    for (const int k_Sym : frame.m_AsyncLetOrder)
    {
        const auto& al = frame.m_AsyncLets.at(k_Sym);
        if (al.m_Continuations.empty() || al.m_DrainEntry.empty())
        {
            continue;
        }
        Begin(al.m_DrainEntry);
        m_Fn.SetEnded(false);
        const auto k_DrainBb = Label();
        const auto k_DropReadyBb = Label();
        const auto k_SwitchCont = Label();
        const auto k_IsReady = m_Fn.Icmp(Pred::Eq, m_Fn.Load(al.m_StateSlot), m_Fn.Integer(m_Types.I8(), "2"));
        m_Fn.Br(k_IsReady, k_DropReadyBb, k_DrainBb);

        Begin(k_DropReadyBb);
        if ((al.m_OutType.m_Form != Type::Form::Named || !(al.m_OutType.m_Name == "void")) &&
            al.m_OutType.NeedsCleanup())
        {
            if (al.m_ResLive.m_Ptr)
            {
                m_Fn.Store(m_Fn.Boolean(false), al.m_ResLive);
            }
            DropAt(al.m_OutType, al.m_ResSlot);
        }
        m_Fn.Store(m_Fn.Integer(m_Types.I8(), "3"), al.m_StateSlot);
        m_Fn.Jump(k_SwitchCont);

        Begin(k_DrainBb);
        const size_t k_K = ++frame.m_NextState;
        if (k_K > frame.m_Resumes.size())
        {
            FailInternal("internal error: more async let drain states than counted");
            return;
        }
        const auto& resume = frame.m_Resumes[k_K - 1];
        frame.m_Begun[k_K - 1] = true;
        m_Fn.Jump(resume);
        Begin(resume);
        if (m_Options.m_Debug == LoweringOptions::Debug::Full)
        {
            const auto k_Replay = frame.m_Declared;
            for (const auto& variable : k_Replay)
            {
                const auto [k_Line, k_Column] = m_Source->Position(variable.m_At);
                m_Sink.DebugVariable(variable.m_Name, k_Line, k_Column, *DebugType(variable.m_Type), variable.m_Storage,
                                     0, variable.m_DerefOffset);
            }
        }
        const Structure* cxStruct = (!al.m_CancelNewLink.empty() && !al.m_CancelScopeLink.empty() &&
                                     m_Partition.m_Functions.contains(al.m_CancelNewLink) &&
                                     m_Partition.m_Functions.contains(al.m_CancelScopeLink))
                                        ? m_Program.LangStruct(LangItem::Context)
                                        : nullptr;
        size_t scopeIdx = SIZE_MAX;
        Type scopeType;
        if (cxStruct)
        {
            for (size_t i = 0; i < cxStruct->m_Fields.size(); ++i)
            {
                if (cxStruct->m_Fields[i].m_Name == "scope")
                {
                    scopeIdx = i;
                    scopeType = cxStruct->m_Fields[i].m_Type;
                    break;
                }
            }
        }
        const bool k_UseCancelScope = cxStruct && scopeIdx != SIZE_MAX;
        Addr cxScope;
        Addr savedScope;
        if (k_UseCancelScope)
        {
            const Addr k_CxAddr = FrameCxAddr(*cxStruct);
            cxScope = m_Fn.Field(k_CxAddr, scopeIdx);
            savedScope = Scratch(scopeType);
            Copy(savedScope, cxScope);
            const auto k_CsSlot = Scratch(al.m_CancelScopeType);
            CallIntoSlot(al.m_CancelNewLink, {}, k_CsSlot);
            const auto k_CancelledScope = Scratch(scopeType);
            CallIntoSlot(al.m_CancelScopeLink, {Arg(k_CsSlot.Value(m_Types))}, k_CancelledScope);
            if (al.m_CancelScopeType.NeedsCleanup())
            {
                DropAt(al.m_CancelScopeType, k_CsSlot);
            }
            Copy(cxScope, k_CancelledScope);
        }
        const auto& pollFn = *m_Partition.m_Functions.at(al.m_PollLink);
        const auto k_Polled = Scratch(pollFn.m_Result);
        const auto& childLocal = m_Locals.at(k_Sym);
        CallIntoSlot(al.m_PollLink, {Arg(childLocal.m_Slot.Value(m_Types)), Arg(frame.m_Cx)}, k_Polled);
        if (k_UseCancelScope)
        {
            if (scopeType.NeedsCleanup())
            {
                DropAt(scopeType, cxScope);
            }
            Copy(cxScope, savedScope);
        }
        const auto k_Pending =
            m_Fn.Icmp(Pred::Eq, m_Fn.Load(m_Fn.Field(k_Polled, 0)), m_Fn.Integer(m_Types.I32(), "1"));
        const auto k_Suspend = Label();
        const auto k_Ready = Label();
        m_Fn.Br(k_Pending, k_Suspend, k_Ready);
        Begin(k_Suspend);
        m_Fn.Store(m_Fn.Integer(m_Types.I32(), std::to_string(k_K)), frame.m_State);
        m_Fn.Store(m_Fn.Integer(m_Types.I32(), "1"), m_Fn.Field(frame.m_PollSlot, 0));
        AsyncReturn();
        Begin(k_Ready);
        if ((al.m_OutType.m_Form != Type::Form::Named || !(al.m_OutType.m_Name == "void")) &&
            al.m_OutType.NeedsCleanup())
        {
            DropAt(al.m_OutType, m_Fn.Field(k_Polled, 1, 0));
        }
        if (al.m_ChildType.NeedsCleanup() && childLocal.m_Live.m_Ptr)
        {
            m_Fn.Store(m_Fn.Boolean(false), childLocal.m_Live);
            DropAt(al.m_ChildType, childLocal.m_Slot);
        }
        m_Fn.Store(m_Fn.Integer(m_Types.I8(), "3"), al.m_StateSlot);
        m_Fn.Jump(k_SwitchCont);

        Begin(k_SwitchCont);
        std::vector<std::pair<Value, std::string>> cases;
        cases.reserve(al.m_Continuations.size());
        for (const auto& cont : al.m_Continuations)
        {
            cases.emplace_back(m_Fn.Integer(m_Types.I32(), std::to_string(cont.m_Id)), cont.m_ContLabel);
        }
        const auto k_Bad = Label();
        m_Fn.Switch(m_Fn.Load(frame.m_DeferCont), k_Bad, cases);
        Begin(k_Bad);
        m_Fn.Unreachable();
    }
    m_Fn.SetEnded(true);
}
void Backend::DropAsyncFrame(const Structure& op, const Addr& object)
{
    std::vector<const Stmt*> defers;
    if (op.m_AsyncFn && op.m_AsyncFn->m_Body)
    {
        CollectDefersStmt(*op.m_AsyncFn->m_Body, defers);
    }
    const bool k_HasDefers =
        !defers.empty() && std::any_of(op.m_AsyncSlots.begin(), op.m_AsyncSlots.end(),
                                       [&](const Structure::AsyncSlot& s)
                                       {
                                           if (s.m_Symbol > -2 || s.m_Flag == SIZE_MAX)
                                           {
                                               return false;
                                           }
                                           const size_t k_Idx = static_cast<size_t>(-2 - s.m_Symbol);
                                           return k_Idx < defers.size() && !IsAsyncDefer(*defers[k_Idx]);
                                       });
    if (k_HasDefers)
    {
        auto savedFrame = std::move(m_AsyncFrame);
        auto savedLocals = std::move(m_Locals);
        const auto k_SavedPartial = m_PartialMoves;
        auto savedDeferred = std::move(m_DeferredCalls);
        auto savedScopes = std::move(m_Scopes);
        auto savedPending = std::move(m_PendingTemporaries);
        auto savedTemps = std::move(m_OwnedTemporaries);
        const bool k_SavedArtificial = m_InArtificial;
        const bool k_SavedAsyncDrop = m_InAsyncDrop;
        const size_t k_SavedUnit = m_CurrentUnit;
        Source* const k_SavedSource = m_Source;
        const Addr k_SavedSourceGlobal = m_SourceGlobal;
        auto savedProjections = std::move(m_Projections);
        m_Projections.clear();
        size_t opUnit = SIZE_MAX;
        for (size_t u = 0; u < m_Program.m_Units.size(); ++u)
        {
            if (m_Program.m_Units[u].get() == op.m_GenericUnit ||
                (!op.m_GenericUnit && m_Program.m_Units[u]->m_Module.m_Name == op.m_ModuleName))
            {
                opUnit = u;
                break;
            }
        }
        if (opUnit < m_Program.m_Units.size())
        {
            const auto& unit = *m_Program.m_Units[opUnit];
            m_CurrentUnit = opUnit;
            m_Source = unit.m_Source;
            auto& dropFile = m_DropSources[opUnit];
            if (!dropFile)
            {
                const auto k_Path = RemapSourcePath(
                    unit.m_RuntimePath.empty() ? unit.m_Source->m_Path : unit.m_RuntimePath, m_Options.m_Remap);
                const std::string k_SrcSym = (m_Cgu.m_StdInstances || unit.m_ShippedStd)
                                                 ? "@.source.drop." + unit.m_Module.m_Name
                                                 : "@.source.drop." + std::to_string(opUnit);
                dropFile = m_Module.Global(k_SrcSym, "private unnamed_addr constant",
                                           m_Types.Array(k_Path.size() + 1, m_Types.I8()), Init::Bytes(k_Path));
            }
            m_SourceGlobal = dropFile;
        }
        m_AsyncFrame.Reset();
        m_Locals.clear();
        m_DeferredCalls.clear();
        m_Scopes.clear();
        m_PendingTemporaries.clear();
        m_OwnedTemporaries.clear();
        m_InArtificial = true;
        m_InAsyncDrop = true;
        auto& frame = m_AsyncFrame.Emplace();
        frame.m_Body = op.m_AsyncFn;
        m_PartialMoves = &op.m_AsyncFn->m_PartialMoves;
        for (const auto& slot : op.m_AsyncSlots)
        {
            if (slot.m_Symbol >= 0)
            {
                Local local;
                local.m_Slot = m_Fn.Field(object, slot.m_Value);
                if (slot.m_Flag != SIZE_MAX)
                {
                    local.m_Live = m_Fn.Field(object, slot.m_Flag);
                }
                frame.m_Slots.emplace(slot.m_Symbol, local);
                m_Locals.emplace(slot.m_Symbol, local);
                if (op.m_Fields[slot.m_Value].m_Type.NeedsCleanup())
                {
                    MovedSlots(slot.m_Symbol);
                }
            }
            else if (slot.m_Symbol <= -2 && slot.m_Flag != SIZE_MAX)
            {
                const size_t k_Idx = static_cast<size_t>(-2 - slot.m_Symbol);
                if (k_Idx < defers.size() && !IsAsyncDefer(*defers[k_Idx]))
                {
                    m_DeferredCalls.emplace(defers[k_Idx], DeferredSlot{m_Fn.Field(object, slot.m_Flag), {}, {}});
                }
            }
        }
        for (size_t i = op.m_AsyncSlots.size(); i > 0; --i)
        {
            const auto& slot = op.m_AsyncSlots[i - 1];
            if (slot.m_Symbol <= -2 && slot.m_Flag != SIZE_MAX)
            {
                const size_t k_Idx = static_cast<size_t>(-2 - slot.m_Symbol);
                if (k_Idx < defers.size())
                {
                    if (IsAsyncDefer(*defers[k_Idx]))
                    {
                        m_Fn.Store(m_Fn.Boolean(false), m_Fn.Field(object, slot.m_Flag));
                    }
                    else
                    {
                        CleanupDeferred(*defers[k_Idx]);
                    }
                }
                continue;
            }
            if (slot.m_Flag == SIZE_MAX)
            {
                continue;
            }
            const ResourceSlot k_Resource{m_Fn.Field(object, slot.m_Value), m_Fn.Field(object, slot.m_Flag),
                                          op.m_Fields[slot.m_Value].m_Type};
            GuardedDrop(k_Resource);
        }
        m_Projections = std::move(savedProjections);
        m_SourceGlobal = k_SavedSourceGlobal;
        m_Source = k_SavedSource;
        m_CurrentUnit = k_SavedUnit;
        m_InAsyncDrop = k_SavedAsyncDrop;
        m_InArtificial = k_SavedArtificial;
        m_AsyncFrame = std::move(savedFrame);
        m_Locals = std::move(savedLocals);
        m_PartialMoves = k_SavedPartial;
        m_DeferredCalls = std::move(savedDeferred);
        m_Scopes = std::move(savedScopes);
        m_PendingTemporaries = std::move(savedPending);
        m_OwnedTemporaries = std::move(savedTemps);
        return;
    }
    for (size_t i = op.m_AsyncSlots.size(); i > 0; --i)
    {
        const auto& slot = op.m_AsyncSlots[i - 1];
        if (slot.m_Flag == SIZE_MAX || slot.m_Symbol <= -2)
        {
            continue;
        }
        const ResourceSlot k_Resource{m_Fn.Field(object, slot.m_Value), m_Fn.Field(object, slot.m_Flag),
                                      op.m_Fields[slot.m_Value].m_Type};
        GuardedDrop(k_Resource);
    }
}
} // namespace Agni::Lowering
