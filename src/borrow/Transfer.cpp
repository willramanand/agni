#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Places.hpp"
#include "borrow/Sparse.hpp"
#include "borrow/Work.hpp"
#include "DiagnosticRules.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/Linear.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

void BorrowChecker::Simple(const Stmt& st, State& state, State::HeldResultsState outer)
{
    const FullExprScope k_FullExpr(*this);
    if (BorrowAborted())
    {
        return;
    }
    switch (st.m_Kind)
    {
    case Stmt::Kind::Binding:
    {
        m_GenericResults.Storage(st.m_Type);
        if (st.m_Name.StartsWith("$s"))
        {
            m_ForHeads.push_back(st.m_Span); // L1 slice 2: a `for` loop's view / iterator
        }
        if (st.m_Destructure)
        {
            m_Destructured.insert(st.m_Symbol); // R4-4: its fields move out past a destructor
        }
        if (!st.m_Expr)
        {
            // D1121: `let x = if ..;` in statement form: x starts unset (as moved
            // out), and each arm of the `if` statement after it assigns x.
            Store(state, st.m_Symbol, st.m_Type, Value{}, m_Scope, st.m_Span);
            if (state.Reachable())
            {
                auto& local = state.LocalMut(st.m_Symbol);
                local.m_Status = Local::Status::Moved;
                local.m_MoveSite = {st.m_Span};
            }
            break;
        }
        auto value = Expression(*st.m_Expr, state);
        if (BorrowAborted() || !state.Reachable())
        {
            return;
        }
        StoreLocal(state, st.m_Symbol, st.m_Type, std::move(value), m_Scope, st.m_Span, *st.m_Expr);
        break;
    }
    case Stmt::Kind::Assign:
    {
        // c7 slice 4 (D736): `a[i] = v` through `a.index_mut(i)` evaluates `v`
        // first, so the
        // `&mut a` loan of the place starts after the operands (`b[0] = b[1]`).
        const Expr& right = st.m_Op == "=" ? *st.m_Expr : *st.m_Expr->m_Args[1];
        // DF.2b (D759): the value may move the place out once (see move_restore).
        struct RestoreScope
        {
            BorrowChecker& m_Owner;
            const Expr *m_Place, *m_Value;
            const std::vector<Access>* m_Targets;
            bool m_Moved;
            ~RestoreScope()
            {
                m_Owner.m_RestorePlace = m_Place;
                m_Owner.m_RestoreValue = m_Value;
                m_Owner.m_RestoreTargets = m_Targets;
                m_Owner.m_RestoreMoved = m_Moved;
            }
        } const k_RestoreScope{*this, m_RestorePlace, m_RestoreValue, m_RestoreTargets, m_RestoreMoved};
        m_RestorePlace = nullptr;
        // HX1.2 (D1000): overwriting a whole local drops its old value after the
        // right side is evaluated, which already released the loans the old value
        // held; keep them for the drop's exclusive use (below), unless the right
        // side moved the old value out.
        LoanSet overwritten;
        bool targetReady = false;
        if (st.m_Op == "=" && st.m_Place->m_Kind == Expr::Kind::Name && st.m_Place->m_LinkName.Empty())
        {
            const auto* old = state.Local(st.m_Place->m_Symbol);
            targetReady = old && old->m_Status == Local::Status::Ready;
            if (old && old->m_Status != Local::Status::Moved && old->m_Type.DropReadsLoans())
            {
                overwritten = old->m_Value.m_References.Def();
            }
        }
        else if (st.m_Op == "=" && st.m_Place->m_Type.DropReadsLoans())
        {
            // HX1.3: a field / referent overwrite (`h.g = G{..}`, `*pg = ..`) drops
            // the old value too. Its carried loans are among those of the place's
            // root local (the holder, or the reference reaching it: a reference
            // carries its referent's loans, D765), so the drop uses all of them (a
            // superset, sound; imprecise: a sibling field's reborrow live across
            // the overwrite is E0202, debt row, seed FO1).
            const Expr* root = st.m_Place.Get();
            while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Dereference) &&
                   !root->m_Args.empty())
            {
                root = root->m_Args[0].Get();
            }
            if (root->m_Kind == Expr::Kind::Name && root->m_LinkName.Empty())
            {
                const auto* holder = state.Local(root->m_Symbol);
                if (holder && holder->m_Status != Local::Status::Moved)
                {
                    overwritten = holder->m_Value.m_References.Def();
                }
            }
        }
        std::optional<Value> early;
        if (st.m_ValueFirst)
        {
            early = Expression(right, state);
            if (BorrowAborted() || !state.Reachable())
            {
                return;
            }
        }
        auto targets = Places(*st.m_Place, state, st.m_Op == "=");
        if (BorrowAborted())
        {
            return;
        }
        // A destination address into a heap allocation must survive evaluation of
        // the RHS. Reserve each owning handle crossed to reach it; payload reads
        // remain permitted.
        for (auto& target : targets)
        {
            for (size_t i = 0; i < target.m_Path.m_Fields.size(); ++i)
            {
                if (target.m_Path.m_Fields[i] != k_OwnerDeref)
                {
                    continue;
                }
                auto handle = target;
                handle.m_Path.m_Fields.resize(i);
                handle.m_HandleRead = true;
                CheckAccess(handle, false, state, st.m_Span);
                if (BorrowAborted())
                {
                    return;
                }
                const auto k_Reservation = Borrow(*st.m_Place, handle, false, state);
                if (BorrowAborted())
                {
                    return;
                }
                target.m_Permits.Insert(k_Reservation.m_Loan);
                AddParent(target, k_Reservation.m_Loan);
                state.Hold({k_Reservation, target.m_Certain});
            }
        }
        if (st.m_Op != "=")
        {
            for (const auto& place : targets)
            {
                CheckAccess(place, false, state, st.m_Span, nullptr, st.m_Place.Get());
                if (BorrowAborted())
                {
                    return;
                }
            }
        }
        else if (!st.m_ValueFirst)
        {
            m_RestorePlace = st.m_Place.Get();
            m_RestoreValue = &right;
            m_RestoreTargets = &targets;
            m_RestoreMoved = false;
        }
        auto value = early ? std::move(*early) : Expression(right, state);
        if (BorrowAborted() || !state.Reachable())
        {
            return;
        }
        SameLoanStore(*st.m_Place, targets, value, state, st.m_Span);
        if (BorrowAborted())
        {
            return;
        }
        if (st.m_Place->m_Kind != Expr::Kind::Name && !overwritten.Empty() &&
            !std::ranges::all_of(targets,
                                 [&](const Access& target)
                                 {
                                     return MovedOut(state, target.m_Path);
                                 }))
        {
            // HX1.3: the old field / referent value is dropped here (D1000's
            // exclusive use), unless the right side or an earlier move took it out
            // (a hole refill).
            DropCarried(overwritten, state, st.m_Span);
            if (BorrowAborted())
            {
                return;
            }
        }
        for (const auto& place : targets)
        {
            for (const int k_Id : value.m_Moves)
            {
                if (place.m_Path.m_Root == LocalRoot(k_Id))
                {
                    FailBorrow(m_Source, "E0205", "overlapping move/reassignment is forbidden", st.m_Span);
                    return;
                }
            }
            // D110: the right side moved a field the target lies in (`x.a.b =
            // f(move x.a)`): the destination is no longer the local's storage.
            if (const auto* local = LocalFind(state, place.m_Path); local && !local->m_MovedFields.empty())
            {
                // One probe per strict prefix of the target, not a scan (R4a.8
                // review).
                const auto& fields = place.m_Path.m_Fields;
                for (size_t length = 0; length < fields.size(); ++length)
                {
                    const Projection k_Prefix(fields.begin(), fields.begin() + static_cast<ptrdiff_t>(length));
                    const auto k_Moved = MovedAt(local->m_MovedFields, k_Prefix);
                    if (k_Moved != local->m_MovedFields.end() && k_Moved->m_Path == k_Prefix)
                    {
                        FailBorrow(m_Source, "E0205", "overlapping move/reassignment is forbidden", st.m_Span);
                        return;
                    }
                }
            }
            CheckAccess(place, true, state, st.m_Span, nullptr, st.m_Place.Get());
            if (BorrowAborted())
            {
                return;
            }
            if (!state.Pending().Empty() && place.m_Path.m_Root.IsLocal() &&
                m_Program.IsLangItem(LangItem::LocalExecutor, st.m_Place->m_Type))
            {
                UpdateRegistrations(state, place.m_Path.m_Root.Symbol(), Local::k_UnknownExecutor);
            }
            if (auto parameter = WholeParameter(place.m_Path, st.m_Place->m_Type); !m_Cancellation && parameter)
            {
                m_Function.m_ReplacesParameters[*parameter] = true;
                m_Function.m_ReplacementSpans[*parameter] = st.m_Span;
            }
        }
        if (st.m_Place->m_Kind == Expr::Kind::Name && !st.m_Place->m_LinkName.Empty())
        {
            // R6a.7 slice 4: an `extern C var` is C storage (C-compatible, no
            // borrows, results or cleanup), not a local the checker tracks.
        }
        else if (st.m_Place->m_Kind == Expr::Kind::Name)
        {
            const int k_Id = st.m_Place->m_Symbol;
            if (const auto& old = state.LocalAt(k_Id); !old.m_PendingResults.Empty())
            {
                if (AnyResult(old.m_Type, old.m_PendingResults))
                {
                    FailBorrow(m_Source, "E0301",
                               "a result cannot be overwritten before it is handled "
                               "or discarded",
                               st.m_Span);
                    return;
                }
                if (AbandonPaths(old.m_Type, old.m_PendingResults))
                {
                    FailLinear(old, "a linear value cannot be overwritten before it is consumed", st.m_Span, k_Id,
                               "overwrite");
                    return;
                }
            }
            // A field of a statement temporary is a place. Reading it need not
            // propagate moves from the initializer of its base into the result.
            // Check the target's transition too, preserving refills of existing
            // holes.
            if (value.m_Moves.Contains(k_Id) ||
                (targetReady && state.LocalAt(k_Id).m_Status != Local::Status::Ready && !NarrowsLocal(right, k_Id)))
            {
                FailBorrow(m_Source, "E0205", "self-move and overlapping move/reassignment are forbidden", st.m_Span);
                return;
            }
            // HX1.2 (D1000): the old value is dropped here, before the new one is
            // stored.
            if (state.LocalAt(k_Id).m_Status != Local::Status::Moved)
            {
                DropCarried(overwritten, state, st.m_Span);
                if (BorrowAborted())
                {
                    return;
                }
            }
            const int k_Level = state.LocalAt(k_Id).m_Scope;
            StoreLocal(state, k_Id, st.m_Type, std::move(value), k_Level, st.m_Span, right);
        }
        else if (st.m_Place->m_Kind == Expr::Kind::Index)
        {
            // PF1.b (D1036): an element write is a weak update of the array's loans
            // (the index is unknown, so every other element may still hold the old
            // ones). Stores through a reference were refused by same_loan_store
            // (E0204).
            if (st.m_Place->m_Type.ContainsBorrow())
            {
                for (const auto& target : targets)
                {
                    auto* local = LocalAt(state, target.m_Path);
                    if (!local)
                    {
                        continue;
                    }
                    for (auto reference : value.m_References.Def())
                    {
                        reference.m_At.insert(reference.m_At.begin(), target.m_Path.m_Fields.begin(),
                                              target.m_Path.m_Fields.end());
                        local->m_Value.m_References.Add(reference);
                    }
                    // Variant facts below the element are unknown now (any element).
                    std::erase_if(local->m_Value.m_Tags,
                                  [&](const auto& fact)
                                  {
                                      return Within(fact.first, target.m_Path.m_Fields);
                                  });
                    if (!local->m_Value.m_References.Empty())
                    {
                        state.AddBorrower(target.m_Path.m_Root.Symbol());
                        state.Touch(target.m_Path.m_Root.Symbol());
                        NoteHolder(local->m_Value.m_References, target.m_Path.m_Root.Symbol(),
                                   Agni::Borrow::NoteSite::Field);
                    }
                }
            }
        }
        else
        {
            // Array elements are copyable values without references or result
            // obligations.
            for (const auto& target : targets)
            {
                auto* local = LocalAt(state, target.m_Path);
                if (!local)
                {
                    // DF.4a: a store through a reference would drop the linear value
                    // there unless it refills a field this body moved out (K16a hole).
                    if (st.m_Place->m_Type.ContainsLinear() && !RefillsHole(state, target.m_Path))
                    {
                        std::string what = "a linear value behind a reference cannot be "
                                           "overwritten (the old value would be dropped)";
                        what += LinearConsumeHint(m_Program, st.m_Place->m_Type);
                        FailBorrowRule(m_Source, DiagnosticRules::k_LinearIndirect, st.m_Span, std::move(what),
                                       "overwrite-through-reference",
                                       "Keep ownership of the old value so it can be consumed.", {},
                                       {{"expression", st.m_Place->m_Span, "the old value is behind this reference"}});
                        return;
                    }
                    RestoreHole(state, target.m_Path);
                    continue;
                }
                // A returned borrow designates some subplace of `prefix`: a result
                // written there may replace any of its results (D149).
                const auto k_Prefix = ObligationPrefix(target.m_Path.m_Fields);
                const bool k_Widened =
                    k_Prefix.size() != target.m_Path.m_Fields.size() && m_GenericResults.Tracks(st.m_Place->m_Type);
                if (const auto k_Old =
                        ProjectResults(local->m_PendingResults, k_Widened ? k_Prefix : target.m_Path.m_Fields);
                    !k_Old.Empty())
                {
                    const Type* at = k_Widened ? TypeAt(local->m_Type, k_Prefix, 0) : &st.m_Place->m_Type;
                    if (!at || AnyResult(*at, k_Old))
                    {
                        FailBorrow(m_Source, "E0301",
                                   "a result field cannot be overwritten before it is "
                                   "handled or discarded",
                                   st.m_Span);
                        return;
                    }
                    if (AbandonPaths(*at, k_Old))
                    {
                        FailLinear(*local, "a linear field cannot be overwritten before it is consumed", st.m_Span,
                                   target.m_Path.m_Root.Symbol(), "overwrite-field");
                        return;
                    }
                }
                if (k_Widened)
                {
                    Reinstate(target.m_Path, st.m_Place->m_Type, state);
                    continue;
                }
                local->m_TaskExecutor = Local::k_UnknownExecutor;
                Embed(local->m_Value, target.m_Path.m_Fields, value);
                // D110: the field (and every field moved below it) is initialised
                // again. They are contiguous from the target's lower bound; the erase
                // shifts the later entries, charged like the insert in move_field.
                auto& moved = local->m_MovedFields;
                const auto k_First = MovedAt(moved, target.m_Path.m_Fields);
                auto last = k_First;
                while (last != moved.end() && PrefixOf(target.m_Path.m_Fields, last->m_Path))
                {
                    ++last;
                }
                if (k_First != last)
                {
                    Charge(static_cast<uint64_t>(moved.end() - k_First));
                    if (BorrowAborted())
                    {
                        return;
                    }
                    moved.erase(k_First, last);
                }
                if (!local->m_Value.m_References.Empty())
                {
                    state.AddBorrower(target.m_Path.m_Root.Symbol());
                    state.Touch(target.m_Path.m_Root.Symbol());
                    NoteHolder(local->m_Value.m_References, target.m_Path.m_Root.Symbol(),
                               Agni::Borrow::NoteSite::Field);
                }
                ReplaceResults(local->m_PendingResults, target.m_Path.m_Fields, value.m_Results);
                if (!local->m_PendingResults.Empty())
                {
                    state.AddPending(target.m_Path.m_Root.Symbol());
                }
            }
        }
        break;
    }
    case Stmt::Kind::Expression:
    case Stmt::Kind::Discard:
        if (st.m_DestructureEnd)
        {
            auto& local = state.LocalMut(st.m_Expr->m_Symbol);
            if (st.m_ConsumeSelf)
            {
                if (local.m_Status != Local::Status::Ready)
                {
                    FailLocalMoved(local, "'self' was already moved or consumed", st.m_Span);
                    return;
                }
                for (const auto& place : PlacePaths(*st.m_Expr, state))
                {
                    if (BorrowAborted())
                    {
                        return;
                    }
                    CheckAccess(place, true, state, st.m_Span);
                    if (BorrowAborted())
                    {
                        return;
                    }
                }
                if (BorrowAborted())
                {
                    return;
                }
                if (const auto k_SIt = m_Program.m_Structures->find(local.m_Type.m_Name.Str());
                    k_SIt != m_Program.m_Structures->end())
                {
                    for (size_t fi = 0; fi < k_SIt->second->m_Fields.size(); ++fi)
                    {
                        const auto& field = k_SIt->second->m_Fields[fi];
                        const Projection k_FieldPath{fi};
                        const auto k_Mv = MovedAt(local.m_MovedFields, k_FieldPath);
                        const bool k_MovedOut =
                            k_Mv != local.m_MovedFields.end() && k_Mv->m_Path == k_FieldPath && k_Mv->m_Certain;
                        if (!k_MovedOut && field.m_Type.ContainsLinear())
                        {
                            FailBorrow(m_Source, "E0208",
                                       "'consume self;' cannot drop unconsumed linear field '" + field.m_Name + "'",
                                       st.m_Span);
                            return;
                        }
                        if (!k_MovedOut && field.m_Type.ContainsResult())
                        {
                            FailBorrow(m_Source, "E0301",
                                       "'consume self;' cannot drop unhandled result field '" + field.m_Name + "'",
                                       st.m_Span);
                            return;
                        }
                    }
                }
                RecordMove(m_Source, st.m_Span, st.m_Expr->m_Span);
            }
            // R4-4: every obligation-bearing field moved out (checker: `..` hides
            // none), so the destructured value ends here, root obligation included.
            AbandonPaths(local.m_Type, local.m_PendingResults);
            local.m_PendingResults = {};
            local.m_Status = Local::Status::Moved;
            local.m_MoveSite = {st.m_Span};
            local.m_Value.m_References.Clear();
            break;
        }
        if (const auto k_Value = Expression(*st.m_Expr, state); st.m_Kind == Stmt::Kind::Expression && !BorrowAborted())
        {
            AbandonPaths(st.m_Expr->m_Type, k_Value.m_Results);
        }
        if (BorrowAborted())
        {
            return;
        }
        break;
    case Stmt::Kind::Defer:
        // L7.7: registration executes nothing eagerly; body runs at exit edges in
        // ForwardBuilder.
        break;
    case Stmt::Kind::Block:
    case Stmt::Kind::If:
    case Stmt::Kind::IfLet:
    case Stmt::Kind::While:
    case Stmt::Kind::For:
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
    case Stmt::Kind::Match:
    case Stmt::Kind::ConstFor:
        FailBorrow(m_Source, "E9000", "internal error: control flow reached a simple statement", st.m_Span);
        return;
    }
    if (BorrowAborted() || !state.Reachable())
    {
        return;
    }
    state.ClearHeld();
    state.SetHeldResults(outer);
    Prune(state, m_Liveness->After(&st));
}

void BorrowChecker::StaticDefsCheck(uint32_t block, size_t index, size_t mark)
{
    if (!m_StepDefs)
    {
        return;
    }
    const MeterPause k_Pause;
    const auto& log = *BorrowSparse::Writes();
    std::unordered_set<int> died;
    for (size_t i = mark; i < log.size(); ++i)
    {
        if (log[i].second == -3)
        {
            died.insert(log[i].first);
        }
    }
    for (size_t i = mark; i < log.size(); ++i)
    {
        const auto [k_Id, k_Origin] = log[i];
        if (k_Origin == -3 || died.contains(k_Id) || m_StepDefs->Contains(block, index, k_Id))
        {
            continue;
        }
        FailBorrow(m_Source, "E9000",
                   "internal error: static defs miss symbol " + std::to_string(k_Id) + " (block " +
                       std::to_string(block) + ", step " + std::to_string(index) + ")",
                   m_Function.m_Span);
        return;
    }
}

void BorrowChecker::Transfer(const BorrowCfg::Forward& graph, const BorrowCfg::ForwardBlock& block, State state,
                             std::vector<std::optional<State>>& outs)
{
    using BorrowCfg::Step;
    outs.assign(block.m_SuccCount, std::nullopt);
    // sp6h static-defs hook: each step's writes (and the branch's) checked
    // against its row.
    struct StaticLog
    {
        bool m_Own;
        explicit StaticLog(BorrowChecker& self) : m_Own(self.m_StepDefs != nullptr && BorrowSparse::Writes() == nullptr)
        {
            if (m_Own)
            {
                self.m_StaticLog.clear();
                BorrowSparse::Writes() = &self.m_StaticLog;
            }
        }
        StaticLog(const StaticLog&) = delete;
        auto operator=(const StaticLog&) -> StaticLog& = delete;
        ~StaticLog()
        {
            if (m_Own)
            {
                BorrowSparse::Writes() = nullptr;
            }
        }
    } const k_StaticScope(*this);
    const auto k_BlockAt = static_cast<uint32_t>(&block - graph.m_Blocks.data());
    const auto k_Steps = graph.BlockSteps(k_BlockAt);
    size_t stepIndex = 0;
    size_t mark = 0;
    const auto k_StartStep = [&](size_t index)
    {
        stepIndex = index;
        mark = BorrowSparse::Writes() ? BorrowSparse::Writes()->size() : 0;
    };
    const auto k_DefsCheck = [&]
    {
        StaticDefsCheck(k_BlockAt, stepIndex, mark);
    };
    const auto k_PropagateLoopExits = [&](const State* fallthrough)
    {
        const auto k_Succs = graph.BlockSuccessors(k_BlockAt);
        for (size_t i = 0; i < outs.size(); ++i)
        {
            const auto k_SuccSteps = graph.BlockSteps(k_Succs[i]);
            if (!k_SuccSteps.empty() && k_SuccSteps[0].m_Kind == Step::Kind::LoopExit)
            {
                const Stmt* const k_ExitStmt = k_SuccSteps[0].m_Stmt;
                std::optional<State> joined;
                for (const auto& [k_St, k_ExitState] : m_PendingLoopExits)
                {
                    if (k_St == k_ExitStmt)
                    {
                        joined = joined ? Unite(std::move(*joined), k_ExitState) : k_ExitState;
                    }
                }
                outs[i] = std::move(joined);
            }
            else if (fallthrough)
            {
                outs[i] = *fallthrough;
            }
        }
        m_PendingLoopExits.clear();
    };
    m_PendingLoopExits.clear();
    for (size_t index = 0; index < k_Steps.size(); ++index)
    {
        if (BorrowAborted())
        {
            return;
        }
        const auto& step = k_Steps[index];
        if (!state.Reachable())
        {
            if (block.m_Branch == BorrowCfg::ForwardBlock::Branch::Goto && !m_PendingLoopExits.empty())
            {
                k_PropagateLoopExits(nullptr);
            }
            return;
        }
        k_StartStep(index);
        m_Scope = step.m_Level;
        const Span k_StepSpan = step.m_Stmt ? step.m_Stmt->m_Span : (step.m_Arm ? step.m_Arm->m_Span : Span{});
        struct StepWorkGuard
        {
            BorrowChecker& m_Self;
            Span m_Span;
            uint64_t m_Before;
            StepWorkGuard(BorrowChecker& self, Span span, uint64_t before)
                : m_Self(self), m_Span(span), m_Before(before)
            {
            }
            StepWorkGuard(const StepWorkGuard&) = delete;
            auto operator=(const StepWorkGuard&) -> StepWorkGuard& = delete;
            ~StepWorkGuard()
            {
                m_Self.RecordStatementWork(m_Span, m_Before);
            }
        } const k_StepWork{*this, k_StepSpan, BorrowWork()};
        switch (step.m_Kind)
        {
        case Step::Kind::Enter:
            Charge(1);
            if (m_Liveness.has_value())
            {
                Prune(state, m_Liveness->Before(step.m_Stmt));
            }
            break;
        case Step::Kind::Simple:
            m_PendingLoopExits.clear();
            Simple(*step.m_Stmt, state);
            break;
        case Step::Kind::Close:
        {
            const auto k_ScopeSyms = graph.ScopeSymbols(step.m_Scope);
            Close(state, step.m_Level, k_ScopeSyms.data(), step.m_Count);
            break;
        }
        case Step::Kind::Prune:
            if (m_Liveness.has_value())
            {
                Prune(state, m_Liveness->After(step.m_Stmt));
            }
            break;
        case Step::Kind::ClearHeld:
            state.ClearHeld();
            break;
        case Step::Kind::LoopExit:
            break;
        case Step::Kind::ArmExpr:
        {
            m_PendingLoopExits.clear();
            const FullExprScope k_FullExpr(*this);
            Expression(*step.m_Arm->m_Expr, state);
            break;
        }
        case Step::Kind::ArmGuard:
            m_PendingLoopExits.clear();
            GuardExpression(*step.m_Arm, state);
            break;
        case Step::Kind::Return:
        {
            m_PendingLoopExits.clear();
            const auto& st = *step.m_Stmt;
            if (st.m_Expr)
            {
                const FullExprScope k_FullExpr(*this);
                const auto k_Value = Expression(*st.m_Expr, state);
                if (BorrowAborted())
                {
                    m_PendingLoopExits.clear();
                    return;
                }
                if (!state.Reachable())
                {
                    k_DefsCheck(); // the expression's writes before it diverged
                    k_PropagateLoopExits(nullptr);
                    return;
                }
                CheckHoles(state,
                           st.m_Span); // K16a: before the result's loans are read
                if (BorrowAborted())
                {
                    m_PendingLoopExits.clear();
                    return;
                }
                VerifyReturn(k_Value, st.m_Span);
                if (BorrowAborted())
                {
                    m_PendingLoopExits.clear();
                    return;
                }
            }
            state.SetHeldResults({});
            // DF.4a: `return err(..)` is an error exit (linear values clean up).
            CheckResults(state, st.m_Span, st.m_Expr && st.m_Expr->m_ResultConstructor && st.m_Expr->m_Text == ".err");
            if (BorrowAborted())
            {
                m_PendingLoopExits.clear();
                return;
            }
            k_DefsCheck();
            k_PropagateLoopExits(nullptr);
            return;
        }
        case Step::Kind::ReturnEval:
        {
            m_PendingLoopExits.clear();
            const auto& st = *step.m_Stmt;
            if (st.m_Expr)
            {
                const FullExprScope k_FullExpr(*this);
                auto value = Expression(*st.m_Expr, state);
                if (BorrowAborted())
                {
                    m_PendingLoopExits.clear();
                    return;
                }
                if (!state.Reachable())
                {
                    k_DefsCheck();
                    k_PropagateLoopExits(nullptr);
                    return;
                }
                CheckHoles(state, st.m_Span);
                if (BorrowAborted())
                {
                    m_PendingLoopExits.clear();
                    return;
                }
                VerifyReturn(value, st.m_Span);
                if (BorrowAborted())
                {
                    m_PendingLoopExits.clear();
                    return;
                }
                state.Defer({&st, -1, {std::move(value)}});
            }
            state.SetHeldResults({});
            break;
        }
        case Step::Kind::ReturnFinish:
        {
            state.DropDeferredIf(
                [](const Deferred& action)
                {
                    return action.m_Scope == -1;
                });
            const bool k_ErrorExit = !step.m_Stmt || (step.m_Stmt->m_Expr && step.m_Stmt->m_Expr->m_ResultConstructor &&
                                                      step.m_Stmt->m_Expr->m_Text == ".err");
            CheckResults(state, step.m_Stmt ? step.m_Stmt->m_Span : m_Function.m_Span, k_ErrorExit);
            if (BorrowAborted())
            {
                return;
            }
            k_DefsCheck();
            return;
        }
        case Step::Kind::End:
            CheckResults(state, m_Function.m_Span, false);
            if (BorrowAborted())
            {
                return;
            }
            k_DefsCheck();
            return;
        }
        if (BorrowAborted())
        {
            return;
        }
        k_DefsCheck();
        if (BorrowAborted())
        {
            return;
        }
    }
    if (BorrowAborted())
    {
        m_PendingLoopExits.clear();
        return;
    }
    if (!state.Reachable())
    {
        if (block.m_Branch == BorrowCfg::ForwardBlock::Branch::Goto && !m_PendingLoopExits.empty())
        {
            k_PropagateLoopExits(nullptr);
        }
        m_PendingLoopExits.clear();
        return;
    }
    k_StartStep(k_Steps.size());
    m_Scope = block.m_Level;
    switch (block.m_Branch)
    {
    case BorrowCfg::ForwardBlock::Branch::Goto:
        k_PropagateLoopExits(&state);
        break;
    case BorrowCfg::ForwardBlock::Branch::If:
        m_PendingLoopExits.clear();
        BranchIf(*block.m_Stmt, std::move(state), outs);
        if (BorrowAborted())
        {
            m_PendingLoopExits.clear();
            return;
        }
        k_PropagateLoopExits(nullptr);
        break;
    case BorrowCfg::ForwardBlock::Branch::Loop:
    {
        m_PendingLoopExits.clear();
        const auto& st = *block.m_Stmt;
        if (st.m_Condition)
        {
            const FullExprScope k_FullExpr(*this);
            Expression(*st.m_Condition, state);
        }
        if (BorrowAborted())
        {
            m_PendingLoopExits.clear();
            return;
        }
        if (!state.Reachable())
        {
            k_PropagateLoopExits(nullptr);
            return;
        }
        state.ClearHeld();
        if (st.m_Kind == Stmt::Kind::ConstFor && st.m_Symbol >= 0)
        {
            auto branch = state;
            Store(branch, st.m_Symbol, st.m_Type, Value{}, m_Scope + 1, st.m_Span);
            if (BorrowAborted())
            {
                m_PendingLoopExits.clear();
                return;
            }
            outs[0] = std::move(branch);
            outs[1] = std::move(state);
            m_PendingLoopExits.clear();
            break;
        }
        k_PropagateLoopExits(&state);
        break;
    }
    case BorrowCfg::ForwardBlock::Branch::Match:
    {
        m_PendingLoopExits.clear();
        const auto k_Succs = graph.BlockSuccessors(k_BlockAt);
        const size_t k_ArmCount = block.m_Stmt->m_Expr->m_Arms.size();
        const bool k_HasScrutineeExit = k_ArmCount < k_Succs.size() && !graph.BlockSteps(k_Succs[k_ArmCount]).empty() &&
                                        graph.BlockSteps(k_Succs[k_ArmCount])[0].m_Kind == Step::Kind::ClearHeld;
        BranchMatch(*block.m_Stmt, std::move(state), outs, k_HasScrutineeExit);
        if (BorrowAborted())
        {
            m_PendingLoopExits.clear();
            return;
        }
        k_PropagateLoopExits(nullptr);
        break;
    }
    }
    k_DefsCheck();
}

} // namespace Agni::BorrowInternal
