#include "sema/async/AsyncInternal.hpp"

#include "AsyncChecks.hpp"
#include "base/OriginWork.hpp"
#include "borrow/Check.hpp"
#include "DiagnosticRules.hpp"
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

namespace Agni::AsyncInternal
{

void Transform::RecordStop(Diagnostic&& diagnostic)
{
    RecordFailure(m_Source, std::move(diagnostic));
    m_Bail = BailKind::Stop;
}
void Transform::FailNonthrowing(std::string code, std::string message, Span span)
{
    RecordStop(Diagnostic{std::move(code), std::move(message), span, m_Source.Locate(span)});
}
void Transform::Slot(int symbol, const std::string& name, const Type& type)
{
    if ((symbol >= 0 || symbol <= -2) && m_Seen.insert(symbol).second)
    {
        m_Frame.push_back({symbol, {name, type}});
    }
}
void Transform::PopGuards(size_t depth)
{
    std::erase_if(m_GuardBindings,
                  [depth](const GuardBinding& b)
                  {
                      return b.m_ScopeDepth > depth;
                  });
}
void Transform::Retain(const std::string& name, const Type& type, int symbol)
{
    if (auto guard = NotAcrossAwaitType(m_Program, type); !guard.empty())
    {
        if (symbol >= 0)
        {
            m_GuardDeclScope.try_emplace(symbol, m_GuardScopeDepth);
            const size_t k_Scope = m_GuardDeclScope[symbol];
            m_GuardBindings.push_back({symbol, name, type, std::move(guard), k_Scope, m_GuardBranchDepth});
        }
        return;
    }
    if (m_Conflict)
    {
        return;
    }
    if (m_Transfer && !HasThreadMarker(m_Program, type, ThreadMarker::Transfer))
    {
        m_Conflict = Conflict{name, &type, ThreadMarker::Transfer};
    }
    else if (m_Share && !HasThreadMarker(m_Program, type, ThreadMarker::Share))
    {
        m_Conflict = Conflict{name, &type, ThreadMarker::Share};
    }
}
void Transform::CheckSuspensionSite(Span span, const Type& opType, const std::string& label, const char* construct)
{
    if (Aborted())
    {
        return;
    }
    if (!m_GuardBindings.empty())
    {
        const auto& g = m_GuardBindings.front();
        std::string shown = g.m_Name.starts_with('$') ? "temporary" : g.m_Name;
        const std::string k_HelpName = g.m_Name.starts_with('$') ? "this value" : g.m_Name;
        shown += ": " + DisplayDiagnosticType(m_Program, g.m_Type);
        RecordStop(DiagnosticRules::Error(
            m_Source, DiagnosticRules::k_NotAcrossAwait, span,
            "`" + shown + "` cannot be held across `" + construct + "` (`" + g.m_GuardType +
                "` is marked `@task::not_across_await`)",
            construct, "Drop or end the scope of `" + k_HelpName + "` before the `" + construct + "`."));
        return;
    }
    if (const auto k_Guard = NotAcrossAwaitType(m_Program, opType); !k_Guard.empty())
    {
        const std::string k_Shown = "temporary: " + DisplayDiagnosticType(m_Program, opType);
        RecordStop(DiagnosticRules::Error(
            m_Source, DiagnosticRules::k_NotAcrossAwait, span,
            "`" + k_Shown + "` cannot be held across `" + construct + "` (`" + k_Guard +
                "` is marked `@task::not_across_await`)",
            construct,
            std::string("Do not pass `@task::not_across_await` values into a suspended `") + construct + "`."));
        return;
    }
    Retain(label, opType);
    if (m_Conflict)
    {
        const auto& [k_Name, k_Type, k_Marker] = *m_Conflict;
        std::string shown = k_Name.starts_with('$') ? "temporary" : k_Name;
        shown += ": " + DisplayDiagnosticType(m_Program, *k_Type);
        const auto k_Promise = k_Marker == ThreadMarker::Transfer ? "Transfer" : "Share";
        const auto k_Policy = k_Marker == ThreadMarker::Transfer ? "@task::local" : "@task::no_share";
        FailNonthrowing("E0865",
                        "`" + shown + "` is kept across `await` in an operation that promises " + k_Promise +
                            ". End its scope before suspension or mark the async fn `" + k_Policy + "`",
                        span);
        return;
    }
}
void Transform::CheckChild(const Expr& e)
{
    CheckSuspensionSite(e.m_Span, e.m_Args[0]->m_Type, "awaited operation", "await");
}
void Transform::Collect(const Stmt& st, bool armScope)
{
    if (Aborted())
    {
        return;
    }
    const auto k_Outer = m_Conflict;
    const size_t k_OuterScope = m_GuardScopeDepth;
    const int k_OuterBranch = m_GuardBranchDepth;
    if (!armScope && st.m_Kind != Stmt::Kind::Binding)
    {
        ++m_GuardScopeDepth;
    }
    if ((st.m_Kind == Stmt::Kind::Binding || st.m_Kind == Stmt::Kind::IfLet) && st.m_Symbol >= 0)
    {
        if (!m_StackOnly)
        {
            Slot(st.m_Symbol, st.m_Name, st.m_Type);
        }
    }
    if (st.m_Kind == Stmt::Kind::IfLet)
    {
        if (st.m_Condition)
        {
            Collect(*st.m_Condition);
        }
        ++m_GuardBranchDepth;
        ++m_GuardScopeDepth;
        if (st.m_Symbol >= 0)
        {
            Retain(st.m_Name, st.m_Type, st.m_Symbol);
        }
        if (st.m_Body)
        {
            Collect(*st.m_Body);
        }
        m_Conflict = k_Outer;
        PopGuards(k_OuterScope + 1);
        m_GuardScopeDepth = k_OuterScope + 1;
        if (st.m_Otherwise)
        {
            Collect(*st.m_Otherwise);
        }
        PopGuards(k_OuterScope);
        m_GuardScopeDepth = k_OuterScope;
        m_GuardBranchDepth = k_OuterBranch;
        return;
    }
    if (st.m_Kind == Stmt::Kind::Binding)
    {
        if (st.m_AsyncLet)
        {
            if (st.m_Expr)
            {
                Collect(*st.m_Expr);
                if (Aborted())
                {
                    return;
                }
            }
            CheckSuspensionSite(st.m_Span, st.m_Type, st.m_Name, "async let");
            if (Aborted())
            {
                return;
            }
            if (st.m_Symbol >= 0)
            {
                m_AsyncLetStmts.emplace(st.m_Symbol, &st);
                m_AsyncLetOrder.push_back(&st);
                Retain(st.m_Name, st.m_Type, st.m_Symbol);
            }
            return;
        }
        for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
        {
            if (*e)
            {
                Collect(**e);
            }
        }
        if (st.m_Symbol >= 0)
        {
            Retain(st.m_Name, st.m_Type, st.m_Symbol);
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::If || st.m_Kind == Stmt::Kind::While || st.m_Kind == Stmt::Kind::For)
    {
        const bool k_SavedStackOnly = m_StackOnly;
        if (!m_StackOnly && !m_HasDeferAwait && !m_HasAsyncLet && !StatementAwaits(st))
        {
            m_StackOnly = true;
        }
        if (st.m_Init)
        {
            Collect(*st.m_Init);
        }
        if (st.m_Kind == Stmt::Kind::If && st.m_Condition)
        {
            Collect(*st.m_Condition);
        }
        ++m_GuardBranchDepth;
        if (st.m_Kind != Stmt::Kind::If)
        {
            for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
            {
                if (*e)
                {
                    Collect(**e);
                }
            }
        }
        if (st.m_Body)
        {
            Collect(*st.m_Body);
        }
        if (st.m_Otherwise)
        {
            m_Conflict = k_Outer;
            PopGuards(k_OuterScope + 1);
            Collect(*st.m_Otherwise);
        }
        if (st.m_Increment)
        {
            Collect(*st.m_Increment);
        }
        m_StackOnly = k_SavedStackOnly;
        m_Conflict = k_Outer;
        PopGuards(k_OuterScope);
        m_GuardScopeDepth = k_OuterScope;
        m_GuardBranchDepth = k_OuterBranch;
        return;
    }
    if (st.m_Kind == Stmt::Kind::Assign)
    {
        for (const E* e : {&st.m_Expr, &st.m_Place})
        {
            if (*e)
            {
                Collect(**e);
            }
        }
        const Expr* root = st.m_Place.Get();
        while (root && (root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
               !root->m_Args.empty() && root->m_Args[0] && !root->m_Args[0]->m_Type.Reference())
        {
            root = root->m_Args[0].Get();
        }
        if (root && root->m_Kind == Expr::Kind::Name && root->m_Symbol >= 0 &&
            !NotAcrossAwaitType(m_Program, root->m_Type).empty())
        {
            const bool k_Active = std::ranges::any_of(m_GuardBindings,
                                                      [&](const GuardBinding& b)
                                                      {
                                                          return b.m_Symbol == root->m_Symbol;
                                                      });
            if (!k_Active)
            {
                const std::string k_Vname = root->m_Text.empty() ? std::string("value") : root->m_Text;
                Retain(k_Vname, root->m_Type, root->m_Symbol);
            }
        }
        m_Conflict = k_Outer;
        PopGuards(k_OuterScope);
        m_GuardScopeDepth = k_OuterScope;
        return;
    }
    if (st.m_Kind == Stmt::Kind::Defer)
    {
        if (m_DeferDepth == 0)
        {
            Slot(-2 - static_cast<int>(m_NextDefer++), "$defer", Type{"u8"});
        }
        if (st.m_Body)
        {
            ++m_DeferDepth;
            ++m_GuardBranchDepth;
            Collect(*st.m_Body);
            m_GuardBranchDepth = k_OuterBranch;
            --m_DeferDepth;
        }
        if (!armScope)
        {
            m_Conflict = k_Outer;
            PopGuards(k_OuterScope);
            m_GuardScopeDepth = k_OuterScope;
        }
        return;
    }
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
    {
        if (*e)
        {
            Collect(**e);
        }
    }
    if (!st.m_Statements.empty())
    {
        int lastAwaitIdx = -1;
        if (!m_StackOnly && !m_HasDeferAwait && !m_HasAsyncLet)
        {
            for (size_t idx = 0; idx < st.m_Statements.size(); ++idx)
            {
                if (st.m_Statements[idx] && StatementAwaits(*st.m_Statements[idx]))
                {
                    lastAwaitIdx = static_cast<int>(idx);
                }
            }
        }
        const bool k_SavedStackOnly = m_StackOnly;
        for (size_t idx = 0; idx < st.m_Statements.size(); ++idx)
        {
            const auto& inner = st.m_Statements[idx];
            if (!inner)
            {
                continue;
            }
            if (!k_SavedStackOnly && !m_HasDeferAwait && !m_HasAsyncLet &&
                (lastAwaitIdx < 0 || static_cast<int>(idx) > lastAwaitIdx))
            {
                m_StackOnly = true;
            }
            Collect(*inner);
            m_StackOnly = k_SavedStackOnly;
        }
    }
    for (const S* branch : {&st.m_Init, &st.m_Body, &st.m_Otherwise, &st.m_Increment})
    {
        if (*branch)
        {
            Collect(**branch);
        }
    }
    if (!armScope)
    {
        m_Conflict = k_Outer;
        PopGuards(k_OuterScope);
        m_GuardScopeDepth = k_OuterScope;
    }
}
void Transform::Collect(const Expr& e)
{
    if (Aborted())
    {
        return;
    }
    if (e.m_Kind == Expr::Kind::Binary && (e.m_Text == "&&" || e.m_Text == "||" || e.m_Text == "??") &&
        e.m_Args.size() == 2)
    {
        if (e.m_Args[0])
        {
            Collect(*e.m_Args[0]);
        }
        if (e.m_Args[1])
        {
            const int k_OuterBranch = m_GuardBranchDepth;
            ++m_GuardBranchDepth;
            Collect(*e.m_Args[1]);
            m_GuardBranchDepth = k_OuterBranch;
        }
    }
    else
    {
        for (const auto& a : e.m_Args)
        {
            if (a)
            {
                Collect(*a);
            }
        }
        if (e.m_UpdateBase)
        {
            Collect(*e.m_UpdateBase);
        }
    }
    if (e.m_Kind == Expr::Kind::Move && !e.m_Args.empty() && e.m_Args[0] && e.m_Args[0]->m_Kind == Expr::Kind::Name &&
        e.m_Args[0]->m_Symbol >= 0)
    {
        const int k_MovedSym = e.m_Args[0]->m_Symbol;
        std::erase_if(m_GuardBindings,
                      [&](const GuardBinding& b)
                      {
                          return b.m_Symbol == k_MovedSym && b.m_BranchDepth == m_GuardBranchDepth;
                      });
    }
    // A checker temporary dies with its statement, which never spans a suspension.
    if (e.m_Kind == Expr::Kind::Await)
    {
        CheckChild(e);
        if (Aborted())
        {
            return;
        }
    }
    const bool k_IsAsyncLetAwait =
        e.m_Kind == Expr::Kind::Await && !e.m_Args.empty() && e.m_Args[0] &&
        ((e.m_Args[0]->m_Kind == Expr::Kind::Move && !e.m_Args[0]->m_Args.empty() && e.m_Args[0]->m_Args[0] &&
          e.m_Args[0]->m_Args[0]->m_Kind == Expr::Kind::Name &&
          m_AsyncLetStmts.contains(e.m_Args[0]->m_Args[0]->m_Symbol)) ||
         (e.m_Args[0]->m_Kind == Expr::Kind::Name && m_AsyncLetStmts.contains(e.m_Args[0]->m_Symbol)));
    if (e.m_Kind == Expr::Kind::Await && !e.m_Args[0]->m_IsPlace && !k_IsAsyncLetAwait)
    {
        Slot(e.m_Symbol, "$awaiting", e.m_Args[0]->m_Type);
    }
    for (const auto& arm : e.m_Arms)
    {
        const auto k_Outer = m_Conflict;
        const size_t k_OuterScope = m_GuardScopeDepth;
        const int k_OuterBranch = m_GuardBranchDepth;
        ++m_GuardScopeDepth;
        ++m_GuardBranchDepth;
        for (size_t i = 0; i < arm->m_Symbols.size() && i < arm->m_Types.size(); ++i)
        {
            const std::string k_ArmName = i < arm->m_Bindings.size() ? arm->m_Bindings[i] : "$arm";
            Slot(arm->m_Symbols[i], k_ArmName, arm->m_Types[i]);
            if (arm->m_Symbols[i] >= 0)
            {
                Retain(k_ArmName, arm->m_Types[i], arm->m_Symbols[i]);
            }
        }
        if (arm->m_Guard)
        {
            Collect(*arm->m_Guard);
        }
        if (arm->m_Body)
        {
            // In an expression arm the final value remains in the scope of the arm's
            // statements, including an `if` value that can itself suspend.
            Collect(*arm->m_Body, true);
        }
        if (arm->m_Expr)
        {
            Collect(*arm->m_Expr);
        }
        m_Conflict = k_Outer;
        PopGuards(k_OuterScope);
        m_GuardScopeDepth = k_OuterScope;
        m_GuardBranchDepth = k_OuterBranch;
    }
}
void Transform::CheckSuspensions(OriginCounters counters)
{
    int top = -1;
    const auto k_Highest = [&](int s)
    {
        top = std::max(top, s);
    };
    for (const auto& p : m_F.m_Parameters)
    {
        k_Highest(p.m_Symbol);
    }
    EachSymbol(*m_F.m_Body, k_Highest);
    m_Next = top + 1;
    std::vector<S> before;
    Statement(m_F.m_Body, before);
    if (Aborted())
    {
        return;
    }
    if (!m_F.m_PartialMoves.empty() && m_Awaits > 0)
    {
        Refuse("moving a field out of a local (a partial move)", m_F.m_Span);
        return;
    }
    if (m_Awaits)
    {
        m_Transfer = HasThreadMarker(m_Program, m_F.m_AsyncOp->m_Type, ThreadMarker::Transfer);
        m_Share = HasThreadMarker(m_Program, m_F.m_AsyncOp->m_Type, ThreadMarker::Share);
    }
    for (const auto& p : m_F.m_Parameters)
    {
        Slot(p.m_Symbol, p.m_Name, p.m_Type);
        if (p.m_Symbol >= 0)
        {
            Retain(p.m_Name, p.m_Type, p.m_Symbol);
        }
    }
    Collect(*m_F.m_Body);
    if (Aborted())
    {
        return;
    }
    // A syntactic move to the left of a nested await executes only after
    // resumption. Check the pending set on the normalized body, even for
    // operations whose only cancellation point is their unpolled state.
    if (std::ranges::any_of(m_Frame,
                            [](const auto& binding)
                            {
                                return binding.second.second.ContainsLinear();
                            }))
    {
        CheckFrameCancellation(m_Program, m_Source, m_F, counters);
    }
}
void Transform::Run(OriginCounters counters)
{
    CheckSuspensions(counters);
    if (Aborted())
    {
        return;
    }
    auto& op = *m_F.m_AsyncOp;
    op.m_AsyncStates = m_Awaits;
    op.m_Fields.clear();
    op.m_AsyncSlots.clear();
    op.m_Fields.reserve(m_Frame.size() * 2 + 1);
    op.m_AsyncSlots.reserve(m_Frame.size());
    const auto k_Field = [&](const std::string& name, const Type& type)
    {
        Field made;
        made.m_Name = name;
        made.m_Type = type;
        made.m_Span = m_F.m_Span;
        op.m_Fields.push_back(std::move(made));
        return op.m_Fields.size() - 1;
    };
    k_Field("$state", Type{"u32"});
    for (const auto& [k_Symbol, k_Named] : m_Frame)
    {
        const auto& [k_Name, k_Type] = k_Named;
        Structure::AsyncSlot entry;
        entry.m_Symbol = k_Symbol;
        if (k_Symbol <= -2)
        {
            entry.m_Flag = k_Field("$defer" + std::to_string(-2 - k_Symbol), Type{"bool"});
            entry.m_Value = entry.m_Flag;
        }
        else
        {
            const bool k_Empty = k_Type.m_Form == Type::Form::Named && k_Type.m_Name == "void";
            entry.m_Value = k_Field(k_Name + "$" + std::to_string(k_Symbol), k_Empty ? Type{"u8"} : k_Type);
            if (k_Type.NeedsCleanup())
            {
                entry.m_Flag = k_Field("$live" + std::to_string(k_Symbol), Type{"bool"});
            }
        }
        op.m_AsyncSlots.push_back(entry);
    }
    if (m_HasDeferAwait || m_HasAsyncLet)
    {
        Structure::AsyncSlot cont;
        cont.m_Symbol = -1;
        cont.m_Value = k_Field("$defer_cont", Type{"u32"});
        cont.m_Flag = SIZE_MAX;
        op.m_AsyncSlots.push_back(cont);
    }
    if ((m_HasDeferAwait || m_HasAsyncLet) &&
        (m_F.m_Result.m_Form != Type::Form::Named || m_F.m_Result.m_Name != "void"))
    {
        Structure::AsyncSlot res;
        res.m_Symbol = -1;
        res.m_Value = k_Field("$result", m_F.m_Result);
        if (m_F.m_Result.NeedsCleanup())
        {
            res.m_Flag = k_Field("$result_live", Type{"bool"});
        }
        op.m_AsyncSlots.push_back(res);
    }
    for (const Stmt* al : m_AsyncLetOrder)
    {
        Structure::AsyncSlot stateSlot;
        stateSlot.m_Symbol = -1;
        stateSlot.m_Value = k_Field("$al_state$" + std::to_string(al->m_Symbol), Type{"u8"});
        stateSlot.m_Flag = SIZE_MAX;
        op.m_AsyncSlots.push_back(stateSlot);
        if (al->m_Condition &&
            (al->m_Condition->m_Type.m_Form != Type::Form::Named || al->m_Condition->m_Type.m_Name != "void"))
        {
            Structure::AsyncSlot resSlot;
            resSlot.m_Symbol = -1;
            resSlot.m_Value = k_Field("$al_res$" + std::to_string(al->m_Symbol), al->m_Condition->m_Type);
            if (al->m_Condition->m_Type.NeedsCleanup())
            {
                resSlot.m_Flag = k_Field("$al_res_live$" + std::to_string(al->m_Symbol), Type{"bool"});
            }
            op.m_AsyncSlots.push_back(resSlot);
        }
    }
    auto& poll = *m_F.m_AsyncPoll;
    for (auto& parameter : poll.m_Parameters)
    { // poll(self, cx); a gen fn's next(self)
        parameter.m_Symbol = m_Next++;
    }
}

} // namespace Agni::AsyncInternal
