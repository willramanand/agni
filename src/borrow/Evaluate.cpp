#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/Places.hpp"
#include "borrow/Work.hpp"
#include "DiagnosticRules.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

auto BorrowChecker::Expression(const Expr& e, State& state, bool inspect) -> Value
{
    if (!state.Reachable())
    {
        return Unknown(e.m_Type);
    }
    if (e.m_InstanceCall)
    {
        m_GenericResults.Call(e);
    }
    if (e.m_Type.m_Form == Type::Form::Array)
    {
        m_GenericResults.Storage(e.m_Type);
    }
    if (BorrowAborted())
    {
        return Unknown(e.m_Type);
    }
    const size_t k_Held = state.Held().size();
    auto heldResults = state.HeldResults();
    auto value = Evaluate(e, state, inspect);
    if (BorrowAborted())
    {
        return Unknown(e.m_Type);
    }
    if (!state.Reachable())
    {
        state.ClearHeld();
        state.SetHeldResults({});
        return value;
    }
    if (state.Held().size() < k_Held)
    {
        FailBorrow(m_Source, "E9000", "internal error: borrowing temporary stack imbalance", e.m_Span);
        return Unknown(e.m_Type);
    }
    state.TruncateHeld(k_Held);
    if (!inspect && !value.m_Results.Empty())
    {
        if (AnyResult(e.m_Type, value.m_Results))
        {
            heldResults.m_Definite = true;
        }
        else if (!m_Function.m_Generics.empty())
        {
            for (const auto& path : value.m_Results)
            {
                const auto* at = Summary(path) ? m_SummaryTypes[path.back()] : TypeAt(e.m_Type, path, 0);
                if (at && (Summary(path) || at->m_Form == Type::Form::Parameter))
                {
                    m_GenericResults.Hold(*at, heldResults.m_Slots);
                }
            }
        }
    }
    state.SetHeldResults(heldResults);
    if (e.m_Type.ContainsBorrow())
    {
        Retain(state, value);
    }
    TouchReferents(state, BorrowCfg::ChainRoot(e));
    if (m_Liveness.has_value())
    {
        Prune(state, m_Liveness->After(&e));
    }
    if (BorrowAborted())
    {
        return Unknown(e.m_Type);
    }
    return value;
}

auto BorrowChecker::Evaluate(const Expr& e, State& state, bool inspect) -> Value
{
    Charge(1);
    const bool k_LangText = (e.m_Literal == Expr::Literal::Text || e.m_Literal == Expr::Literal::CText ||
                             e.m_Literal == Expr::Literal::WText) &&
                            e.m_Type.RefStruct();
    if (e.m_Kind == Expr::Kind::Integer &&
        (e.m_Literal == Expr::Literal::Bytes || e.m_Literal == Expr::Literal::DirEntries || k_LangText))
    {
        // L4: `@build::embed` bytes: a shared loan on the static-text root (program
        // lifetime, never written); a text literal's StringView alike (D427, D776),
        // the loan at its one field (`data`, D781: an ordinary ref struct value).
        // SA.5: a `c"..."` / `w"..."` literal's CStr / WStr the same way (D785).
        Value result;
        const Access k_Text{{GlobalRoot(k_StaticTextName), {}}, {}, false, true};
        auto reference = Borrow(e, k_Text, false, state);
        if (BorrowAborted())
        {
            return result;
        }
        if (k_LangText)
        {
            reference.m_At = {0};
        }
        result.m_References.Add(reference);
        return result;
    }
    switch (e.m_Kind)
    {
    case Expr::Kind::Await:
    {
        // R9 step 3: an operation temporary is consumed; a named one is polled in
        // place (D1058, read here; step 5 makes it the loan holder across the
        // suspension).
        auto value = Expression(*e.m_Args[0], state, e.m_Args[0]->m_IsPlace);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        if (m_Cancellation && state.Reachable())
        {
            // The operand has been evaluated; a child polled by value stays there
            // until ready.
            if (!e.m_Args[0]->m_IsPlace)
            {
                CheckRollback(e.m_Args[0]->m_Type, value.m_Results, e.m_Span, k_OnAwait, -1);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
            }
            Charge(1 + state.Pending().Size());
            for (const int k_Id : state.Pending())
            {
                if (const auto* local = state.Local(k_Id))
                {
                    CheckRollback(local->m_Type, local->m_PendingResults, e.m_Span, k_OnAwait, k_Id);
                    if (BorrowAborted())
                    {
                        return Unknown(e.m_Type);
                    }
                }
            }
        }
        Value result = Unknown(e.m_Type);
        if (!e.m_Args[0]->m_IsPlace)
        {
            result.m_Moves = std::move(value.m_Moves);
        }
        return result;
    }
    case Expr::Kind::Try:
    {
        const auto k_Outer = state.HeldResults();
        auto value = Expression(*e.m_Args[0], state);
        if (BorrowAborted() || !state.Reachable())
        {
            return Unknown(e.m_Type);
        }
        if (e.m_Args[0]->m_Type.m_Form == Type::Form::Optional)
        {
            if (value.m_Absences.Contains(0))
            {
                auto absentState = state;
                absentState.SetHeldResults(k_Outer);
                // FR-931: absence exits as an ordinary `return null;` (errorExit = false),
                // enforcing open move holes (E0206), earlier unhandled results (E0301),
                // and live linear obligations (E0208).
                CheckResults(absentState, e.m_Span, false);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
            }
            if (!value.Present())
            {
                state.SetReachable(false);
                return Unknown(e.m_Type);
            }
            state.SetHeldResults(k_Outer);
            auto payload = ProjectValue(value, {k_OptionalPayload}, e.m_Type);
            payload.m_Moves = std::move(value.m_Moves);
            return payload;
        }
        if (!value.m_Results.Empty())
        {
            state.SetHeldResults(k_Outer);
            if (MayTag(value, {}, 1))
            {
                const auto k_Error = ProjectValue(value, {1, 0}, *e.m_Args[0]->m_Type.m_Error);
                VerifyReturn(k_Error, e.m_Span);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
                CheckResults(state, e.m_Span, true);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
            }
        }
        if (!MayTag(value, {}, 0))
        {
            state.SetReachable(false);
            return Unknown(e.m_Type);
        }
        auto payload = ProjectValue(value, {0, 0}, e.m_Type);
        payload.m_Moves = std::move(value.m_Moves);
        return payload;
    }
    case Expr::Kind::Match:
    {
        const size_t k_OuterHeld = state.Held().size();
        const auto k_HeldResults = state.HeldResults();
        const auto k_Scrutinee = MatchScrutinee(e, state);
        if (BorrowAborted() || !state.Reachable())
        {
            return Unknown(e.m_Type);
        }
        state.SetHeldResults(k_HeldResults);
        if (const auto& type = e.m_Args[0]->m_Type; type.Reference() && type.m_Element->m_Form == Type::Form::Result)
        {
            Discharge(k_Scrutinee, state, e.m_Args[0]->m_Span);
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
        }
        const auto k_Referent = BorrowedReferent(e, k_Scrutinee, state);
        FreezeGuards(e, k_Scrutinee);
        state.TruncateHeld(k_OuterHeld);
        const auto k_Held = state.Held();
        std::optional<State> joined;
        std::optional<Value> value;
        const bool k_HasStructPattern = std::any_of(e.m_Arms.begin(), e.m_Arms.end(),
                                                    [](const auto& a)
                                                    {
                                                        return a->m_IsStructPattern;
                                                    });
        for (const auto& arm : e.m_Arms)
        {
            if (!MatchArmPossible(e, *arm, k_Scrutinee, k_HasStructPattern))
            {
                continue;
            }
            const FullExprScope k_ArmExpr(*this);
            auto branch = state;
            if (k_Referent)
            {
                Narrow(e, *arm, *k_Referent, branch);
            }
            const auto k_ClosePending = [&](size_t from, int scope, const int* syms, size_t count) -> bool
            {
                for (size_t idx = from; idx < m_PendingLoopExits.size(); ++idx)
                {
                    Close(m_PendingLoopExits[idx].second, scope, syms, count);
                    if (BorrowAborted())
                    {
                        return false;
                    }
                    m_PendingLoopExits[idx].second.ClearHeld();
                    m_PendingLoopExits[idx].second.SetHeldResults({});
                }
                return true;
            };
            const size_t k_ArmExitMark = m_PendingLoopExits.size();
            ++m_Scope;
            for (size_t i = 0; i < arm->m_Symbols.size(); ++i)
            {
                if (arm->m_Symbols[i] >= 0)
                {
                    auto payload = MatchPayload(e, *arm, i, k_Scrutinee, branch);
                    if (BorrowAborted())
                    {
                        --m_Scope;
                        return Unknown(e.m_Type);
                    }
                    Store(branch, arm->m_Symbols[i], arm->m_Types[i], std::move(payload), m_Scope, arm->m_Span);
                    if (BorrowAborted())
                    {
                        --m_Scope;
                        return Unknown(e.m_Type);
                    }
                }
            }
            Prune(branch, m_Liveness->Arm(arm.Get()));
            if (BorrowAborted())
            {
                --m_Scope;
                return Unknown(e.m_Type);
            }
            if (arm->m_Guard)
            { // D649: reads / borrows only (E0313 refuses moves)
                GuardExpression(*arm, branch);
                if (BorrowAborted())
                {
                    --m_Scope;
                    return Unknown(e.m_Type);
                }
            }
            if (arm->m_Body && !arm->m_Expr)
            { // RF2.d.2 (D1068): a leaving block arm
                LeavingArm(*arm->m_Body, branch);
                if (BorrowAborted())
                {
                    --m_Scope;
                    return Unknown(e.m_Type);
                }
                if (!k_ClosePending(k_ArmExitMark, m_Scope, arm->m_Symbols.data(), arm->m_Symbols.size()))
                {
                    --m_Scope;
                    return Unknown(e.m_Type);
                }
                Close(branch, m_Scope, arm->m_Symbols.data(), arm->m_Symbols.size());
                --m_Scope;
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
                branch.SetHeld(k_Held);
                branch.SetHeldResults(k_HeldResults);
                joined = joined ? Unite(std::move(*joined), branch) : std::move(branch);
                continue;
            }
            // D1107: an `if` arm's straight-line statements run before its value,
            // their bindings in the arm scope (closed with the payload bindings
            // below).
            std::vector<int> armLocals = arm->m_Symbols;
            if (arm->m_Body)
            {
                const auto k_WalkArmBlock = [&](const auto& self, const Stmt& blk, bool isInner) -> bool
                {
                    std::vector<int> innerLocals;
                    if (isInner)
                    {
                        ++m_Scope;
                    }
                    for (const auto& st : blk.m_Statements)
                    {
                        if (!st || !branch.Reachable())
                        {
                            continue;
                        }
                        const size_t k_StmtExitMark = m_PendingLoopExits.size();
                        if (st->m_Kind == Stmt::Kind::Block)
                        {
                            if (!self(self, *st, true))
                            {
                                if (isInner)
                                {
                                    --m_Scope;
                                }
                                return false;
                            }
                            if (isInner &&
                                !k_ClosePending(k_StmtExitMark, m_Scope, innerLocals.data(), innerLocals.size()))
                            {
                                --m_Scope;
                                return false;
                            }
                            continue;
                        }
                        Simple(*st, branch, k_HeldResults);
                        if (BorrowAborted())
                        {
                            if (isInner)
                            {
                                --m_Scope;
                            }
                            return false;
                        }
                        if (isInner && !k_ClosePending(k_StmtExitMark, m_Scope, innerLocals.data(), innerLocals.size()))
                        {
                            --m_Scope;
                            return false;
                        }
                        if (st->m_Kind == Stmt::Kind::Binding && st->m_Symbol >= 0)
                        {
                            (isInner ? innerLocals : armLocals).push_back(st->m_Symbol);
                        }
                    }
                    if (isInner)
                    {
                        Close(branch, m_Scope, innerLocals.data(), innerLocals.size());
                        --m_Scope;
                        if (BorrowAborted())
                        {
                            return false;
                        }
                    }
                    return true;
                };
                if (!k_WalkArmBlock(k_WalkArmBlock, *arm->m_Body, false))
                {
                    --m_Scope;
                    return Unknown(e.m_Type);
                }
            }
            auto result = Expression(*arm->m_Expr, branch);
            if (BorrowAborted())
            {
                --m_Scope;
                return Unknown(e.m_Type);
            }
            if (arm->m_Terminates)
            { // D1107: a `never` call value leaves
                branch.SetReachable(false);
            }
            // sp6f2: under the sparse engine the escape summary decides; a hit
            // replays the per-reference scan below (raising nothing = E9000).
            const bool k_Scan = m_RegionChecks && branch.Reachable() &&
                                (!HSide() || EscapeOf(result.m_References).m_MaxScope >= m_Scope);
            if (BorrowAborted())
            {
                --m_Scope;
                return Unknown(e.m_Type);
            }
            for (const auto& reference : k_Scan ? result.m_References.Check() : NoLoans())
            {
                const auto k_Origin =
                    m_RootScopes.find(m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path.m_Root);
                if (k_Origin != m_RootScopes.end() && k_Origin->second >= m_Scope)
                {
                    FailBorrowRule(m_Source, DiagnosticRules::k_BorrowArmEscape, arm->m_Span,
                                   e.m_Text.starts_with("if") ? "an `if` expression value cannot borrow a local of its "
                                                                "arm"
                                                              : "a match result cannot borrow an arm-local payload",
                                   "yield-reference",
                                   "Borrow a value declared outside the arm or return an owned "
                                   "value.",
                                   {},
                                   {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                                     "the borrowed value originates here"}});
                    --m_Scope;
                    return Unknown(e.m_Type);
                }
            }
            if (BorrowAborted())
            {
                --m_Scope;
                return Unknown(e.m_Type);
            }
            if (k_Scan && HSide())
            {
                FailBorrow(m_Source, "E9000",
                           "internal error: the replay of a match result check raised "
                           "nothing",
                           arm->m_Span);
                --m_Scope;
                return Unknown(e.m_Type);
            }
            if (!k_ClosePending(k_ArmExitMark, m_Scope, armLocals.data(), armLocals.size()))
            {
                --m_Scope;
                return Unknown(e.m_Type);
            }
            Close(branch, m_Scope, armLocals.data(), armLocals.size());
            --m_Scope;
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            branch.SetHeld(k_Held);
            branch.SetHeldResults(k_HeldResults);
            if (branch.Reachable())
            {
                value = value ? Unite(std::move(*value), result) : std::move(result);
            }
            joined = joined ? Unite(std::move(*joined), branch) : std::move(branch);
        }
        if (!joined)
        {
            state.SetReachable(false);
            return Unknown(e.m_Type);
        }
        state = std::move(*joined);
        if (!value)
        {
            return Unknown(e.m_Type);
        }
        value->m_Moves.Insert(k_Scrutinee.m_Moves.begin(), k_Scrutinee.m_Moves.end());
        return std::move(*value);
    }
    case Expr::Kind::Name:
    {
        for (const auto& place : Places(e, state))
        {
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            if (m_ReborrowHolders && e.m_Type.Reference())
            {
                Access holder = place;
                holder.m_Mut = true;
                holder.m_HeldLimit = m_ReborrowHolders->m_HeldLimit;
                CheckAccess(holder, true, state, m_ReborrowHolders->m_Span, m_ReborrowHolders->m_Site);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
                m_ReborrowHolders->m_Places.push_back(std::move(holder));
            }
            else
            {
                CheckAccess(place, false, state, e.m_Span);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
            }
        }
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        if (!e.m_LinkName.Empty())
        {
            // HX1.4 (H4.3): a module-level value is never copied out unless Copy (a
            // `let p = STATIC;` duplicated a noncopyable static and dropped the
            // copy).
            if (!inspect && !e.m_Type.Copyable())
            {
                FailBorrow(m_Source, "E0205",
                           "a noncopyable static cannot be copied or moved out; borrow it "
                           "with `&`",
                           e.m_Span);
                return Unknown(e.m_Type);
            }
            return Unknown(e.m_Type);
        }
        if (e.m_Symbol < 0 && e.m_Type.Integer())
        {
            return Unknown(e.m_Type);
        }
        const auto* found = state.Local(e.m_Symbol);
        if (!found)
        {
            FailBorrow(m_Source, "E9000", "internal error: missing local in borrow checking", e.m_Span);
            return Unknown(e.m_Type);
        }
        RequireReady(*found, e.m_Span);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        // R3d.6 facts hook (D282): a holder read keeps its loans live.
        if (BorrowFactsSink())
        {
            for (const auto& reference : found->m_Value.m_References.Check())
            {
                for (const int k_Id : reference.m_Permits)
                {
                    const auto& loan = m_Loans.at(static_cast<size_t>(k_Id));
                    RecordLoanUse(m_Source, loan.m_Span, loan.m_Mut, e.m_Span);
                }
            }
        }
        if (!inspect && !e.m_Type.Copyable())
        {
            constexpr auto k_Message = "an existing noncopyable value requires explicit move";
            RejectDiscard(e, *found, k_Message);
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            SuggestArgumentMove(e, state, k_Message);
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            FailBorrow(m_Source, "E0205", k_Message, e.m_Span);
            return Unknown(e.m_Type);
        }
        if (!inspect && m_GenericResults.Tracks(e.m_Type) && !found->m_PendingResults.Empty())
        {
            state.LocalMut(e.m_Symbol).m_PendingResults.Clear();
            found = state.Local(e.m_Symbol);
        }
        return found->m_Value;
    }
    case Expr::Kind::Borrow:
        return EvaluateBorrow(e, state);
    case Expr::Kind::RawAddress:
        // Spec 15 Raw memory rule 2 / D579: the place's move state is checked
        // (moved or partly moved -> E0201 / E0203 / E0206), but no loan is made
        // and no live loan is consulted, so `&raw` works under a live `&mut`. The
        // pointer carries no reference.
        Places(*e.m_Args[0], state);
        return {};
    case Expr::Kind::Move:
        return EvaluateMove(e, state);
    case Expr::Kind::Index:
    case Expr::Kind::Dereference:
    case Expr::Kind::Member:
        return EvaluatePlace(e, state, inspect);
    case Expr::Kind::Length:
        for (const auto& place : Places(*e.m_Args[0], state))
        {
            CheckAccess(place, false, state, e.m_Span);
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
        }
        return Unknown(e.m_Type);
    case Expr::Kind::ArrayLiteral:
    {
        // PF1.b (D1036): an array of borrowed elements holds the join of their
        // loans.
        Value joined = Unknown(e.m_Type);
        bool first = true;
        for (const auto& element : e.m_Args)
        {
            auto item = Expression(*element, state);
            if (BorrowAborted() || !state.Reachable())
            {
                break;
            }
            if (e.m_Type.ContainsBorrow())
            {
                joined = first ? std::move(item) : Unite(std::move(joined), item);
                first = false;
            }
        }
        return joined;
    }
    case Expr::Kind::Subslice:
        return Subslice(e, state);
    case Expr::Kind::ArrayRepeat:
        // The element is evaluated once (even for count 0) and copied; the count
        // is constant. PF1.b: every copy holds the element's loans.
        if (auto item = Expression(*e.m_Args[0], state); e.m_Type.ContainsBorrow())
        {
            return item;
        }
        return Unknown(e.m_Type);
    case Expr::Kind::Null:
    {
        Value value;
        value.m_Terminal = false;
        value.m_Absences.Insert(0);
        SetTags(value, {}, {0});
        return value;
    }
    case Expr::Kind::Present:
    {
        auto payload = Expression(*e.m_Args[0], state);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        auto result = Unknown(e.m_Type);
        result.m_Results.Clear();
        Embed(result, {k_OptionalPayload}, payload);
        result.m_Moves = std::move(payload.m_Moves);
        SetTags(result, {}, {1});
        RefreshPresence(result, e.m_Type);
        return result;
    }
    case Expr::Kind::OptionalTest:
        Expression(*e.m_Args[0], state, true);
        return Unknown(e.m_Type);
    case Expr::Kind::Call:
        return EvaluateCall(e, state);
    case Expr::Kind::Initializer:
    case Expr::Kind::Variant:
    {
        auto result = Unknown(e.m_Type);
        result.m_Results.Clear();
        if (e.m_Kind == Expr::Kind::Initializer && e.m_UpdateBase)
        {
            std::vector<Value> overrides;
            overrides.reserve(e.m_Args.size());
            for (const auto& arg : e.m_Args)
            {
                auto value = Expression(*arg, state);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
                result.m_Moves.Insert(value.m_Moves.begin(), value.m_Moves.end());
                overrides.push_back(std::move(value));
            }
            const auto k_Base = Expression(*e.m_UpdateBase, state);
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            result.m_Moves.Insert(k_Base.m_Moves.begin(), k_Base.m_Moves.end());
            Embed(result, {}, k_Base);
            for (size_t i = 0; i < overrides.size(); ++i)
            {
                Embed(result, {e.m_FieldIndices[i]}, overrides[i]);
            }
        }
        else
        {
            for (size_t i = 0; i < e.m_Args.size(); ++i)
            {
                const auto k_Value = Expression(*e.m_Args[i], state);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
                result.m_Moves.Insert(k_Value.m_Moves.begin(), k_Value.m_Moves.end());
                Projection prefix;
                if (e.m_Kind == Expr::Kind::Variant)
                {
                    prefix.push_back(static_cast<size_t>(e.m_Symbol));
                }
                prefix.push_back(e.m_FieldIndices[i]);
                Embed(result, prefix, k_Value);
            }
        }
        if (e.m_Kind == Expr::Kind::Variant)
        {
            SetTags(result, {}, {static_cast<size_t>(e.m_Symbol)});
        }
        // DF.4a: a literal of a linear root type opens its own obligation (spec 9
        // Linear).
        if (e.m_Type.m_Form == Type::Form::Result ||
            (e.m_Type.m_Form == Type::Form::Named && e.m_Type.m_Traits && e.m_Type.m_Traits->m_LinearRoot))
        {
            result.m_Results.Insert(Projection{});
        }
        return result;
    }
    case Expr::Kind::Binary:
        if (e.m_Text == "??" || e.m_Text == "&&" || e.m_Text == "||")
        {
            const size_t k_Held = state.Held().size();
            const auto k_HeldResults = state.HeldResults();
            auto left = Expression(*e.m_Args[0], state);
            if (BorrowAborted() || !state.Reachable())
            {
                return Unknown(e.m_Type);
            }
            if (e.m_Text == "??" && !left.m_Absences.Contains(0))
            {
                return ProjectValue(left, {k_OptionalPayload}, e.m_Type);
            }
            if (e.m_Text != "??" && e.m_Args[0]->m_Constant &&
                ((e.m_Text == "&&" && !*e.m_Args[0]->m_Constant) || (e.m_Text == "||" && *e.m_Args[0]->m_Constant)))
            {
                auto result = Unknown(e.m_Type);
                result.m_Moves = std::move(left.m_Moves);
                return result;
            }
            State rightState = state;
            rightState.TruncateHeld(k_Held);
            if (e.m_Text == "??")
            {
                // This branch proves absence, so the left operand holds no result
                // payload.
                rightState.SetHeldResults(k_HeldResults);
            }
            std::vector<int> rightPruned;
            auto outerLog = std::exchange(m_PruneLog, &rightPruned);
            auto right = [&]
            {
                struct Restore
                {
                    std::vector<int>*& m_Slot;
                    std::vector<int>* m_Saved;
                    ~Restore()
                    {
                        m_Slot = m_Saved;
                    }
                } const k_Restore{m_PruneLog, outerLog};
                return Expression(*e.m_Args[1], rightState);
            }();
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            if (outerLog)
            { // a nested operand's drops are drops of the enclosing
              // one too
                outerLog->insert(outerLog->end(), rightPruned.begin(), rightPruned.end());
            }
            right.m_Moves.Insert(left.m_Moves.begin(), left.m_Moves.end());
            if (e.m_Text == "??")
            {
                auto payload = ProjectValue(left, {k_OptionalPayload}, e.m_Type);
                if (!left.Present())
                {
                    state = std::move(rightState);
                    return right;
                }
                if (!left.m_Absences.Contains(0))
                {
                    return payload;
                }
                if (!rightState.Reachable())
                {
                    return payload;
                }
                rightState.TouchAll(rightPruned.begin(), rightPruned.end());
                state = Unite(std::move(state), rightState);
                return Unite(std::move(payload), right);
            }
            if (!rightState.Reachable())
            {
                if (e.m_Args[0]->m_Constant)
                {
                    state = std::move(rightState);
                }
                auto result = Unknown(e.m_Type);
                result.m_Moves = std::move(left.m_Moves);
                return result;
            }
            rightState.TouchAll(rightPruned.begin(), rightPruned.end());
            state = e.m_Args[0]->m_Constant ? std::move(rightState) : Unite(std::move(state), rightState);
            auto result = Unknown(e.m_Type);
            result.m_Moves = std::move(right.m_Moves);
            return result;
        }
        [[fallthrough]];
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Unary:
    case Expr::Kind::Cast:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::PointerMethod:
        return EvaluateCastAndIntrinsics(e, state);
    }
}

} // namespace Agni::BorrowInternal
