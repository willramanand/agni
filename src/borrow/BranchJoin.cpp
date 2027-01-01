#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <optional>
#include <queue>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/Places.hpp"
#include "borrow/Ssa.hpp"
#include "borrow/StaticDefs.hpp"
#include "borrow/Tables.hpp"
#include "borrow/Undo.hpp"
#include "borrow/Work.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

void BorrowChecker::BranchIf(const Stmt& st, State state, std::vector<std::optional<State>>& outs)
{
    // Spec l.263: `if let v = &opt` / `&mut opt` binds `&T` / `&mut T` to the
    // payload.
    const bool k_Borrowed = st.m_Kind == Stmt::Kind::IfLet && st.m_Condition->m_Type.Reference();
    Value value;
    {
        const FullExprScope k_FullExpr(*this);
        value = k_Borrowed ? ScrutineeValue(*st.m_Condition, state) : Expression(*st.m_Condition, state);
    }
    if (BorrowAborted() || !state.Reachable())
    {
        return;
    }
    state.ClearHeld();
    state.SetHeldResults({});
    if (k_Borrowed)
    {
        // The referent's presence is not tracked: both edges stay possible.
        auto branch = state;
        auto payload = BorrowedPayload(*st.m_Condition, value, {k_OptionalPayload}, st.m_Type, branch);
        if (BorrowAborted())
        {
            return;
        }
        Store(branch, st.m_Symbol, st.m_Type, std::move(payload), m_Scope + 1, st.m_Span);
        if (BorrowAborted())
        {
            return;
        }
        PruneBody(branch, st);
        if (BorrowAborted())
        {
            return;
        }
        outs[0] = std::move(branch);
        outs[1] = std::move(state);
        return;
    }
    if (st.m_Kind == Stmt::Kind::IfLet)
    {
        if (value.Present())
        {
            auto present = ProjectValue(value, {k_OptionalPayload}, st.m_Type);
            auto branch = state;
            Store(branch, st.m_Symbol, st.m_Type, std::move(present), m_Scope + 1, st.m_Span);
            if (BorrowAborted())
            {
                return;
            }
            PruneBody(branch, st);
            if (BorrowAborted())
            {
                return;
            }
            outs[0] = std::move(branch);
        }
        if (value.m_Absences.Contains(0))
        {
            outs[1] = std::move(state);
        }
        return;
    }
    outs[0] = state;
    outs[1] = std::move(state);
}

void BorrowChecker::BranchMatch(const Stmt& st, State state, std::vector<std::optional<State>>& outs,
                                bool hasScrutineeExit)
{
    const auto& e = *st.m_Expr;
    const auto k_Outer = state.HeldResults();
    Value scrutinee;
    {
        const FullExprScope k_FullExpr(*this);
        scrutinee = MatchScrutinee(e, state);
    }
    if (BorrowAborted() || !state.Reachable())
    {
        return;
    }
    state.SetHeldResults(k_Outer);
    state.ClearHeld();
    FreezeGuards(e, scrutinee);
    if (hasScrutineeExit && e.m_Arms.size() < outs.size())
    {
        outs[e.m_Arms.size()] = state;
    }
    const bool k_HasStructPattern = std::any_of(e.m_Arms.begin(), e.m_Arms.end(),
                                                [](const auto& a)
                                                {
                                                    return a->m_IsStructPattern;
                                                });
    for (size_t index = 0; index < e.m_Arms.size(); ++index)
    {
        if (BorrowAborted())
        {
            return;
        }
        const auto& arm = e.m_Arms[index];
        if (!MatchArmPossible(e, *arm, scrutinee, k_HasStructPattern))
        {
            continue;
        }
        auto branch = state;
        ++m_Scope;
        for (size_t i = 0; i < arm->m_Symbols.size(); ++i)
        {
            if (arm->m_Symbols[i] >= 0)
            {
                auto payload = MatchPayload(e, *arm, i, scrutinee, branch);
                if (BorrowAborted())
                {
                    --m_Scope;
                    return;
                }
                Store(branch, arm->m_Symbols[i], arm->m_Types[i], std::move(payload), m_Scope, arm->m_Span);
                if (BorrowAborted())
                {
                    --m_Scope;
                    return;
                }
            }
        }
        --m_Scope;
        if (m_Liveness.has_value())
        {
            Prune(branch, m_Liveness->Arm(arm.Get()));
        }
        if (BorrowAborted())
        {
            return;
        }
        outs[index] = std::move(branch);
    }
}

void BorrowChecker::Forward(State start)
{
    struct ForwardCfgScope
    {
        BorrowTables& m_T;
        BorrowCfg::Forward m_Owned;
        bool m_Pooled = false;
        ForwardCfgScope(BorrowTables& tables, const Stmt& body) : m_T(tables)
        {
            if (!tables.m_ForwardCfgInUse)
            {
                BorrowCfg::BuildForwardInto(body, m_T.m_ForwardCfg);
                m_T.m_ForwardCfgInUse = true;
                m_Pooled = true;
            }
            else
            {
                BorrowCfg::BuildForwardInto(body, m_Owned);
            }
        }
        ForwardCfgScope(const ForwardCfgScope&) = delete;
        auto operator=(const ForwardCfgScope&) -> ForwardCfgScope& = delete;
        ~ForwardCfgScope()
        {
            if (m_Pooled)
            {
                m_T.m_ForwardCfgInUse = false;
            }
        }
        [[nodiscard]]
        auto Get() const noexcept -> const BorrowCfg::Forward&
        {
            return m_Pooled ? m_T.m_ForwardCfg : m_Owned;
        }
    } const k_ForwardScope(m_Tables, *m_Function.m_Body);
    const auto& graph = k_ForwardScope.Get();
    const auto k_Rank = BorrowCfg::ForwardRank(graph);
    // sp6h: this pass's static-defs rows (CROSSCHECK; the oracle pass nests its
    // own).
    std::optional<MayDefs> defClasses;
    std::optional<StaticDefs> defs;
    if (SparseCrosscheck())
    {
        const MeterPause k_Pause;
        defClasses.emplace(m_Function, m_Program);
        defs.emplace(*defClasses, graph, m_Policy.m_Fault == Agni::Borrow::Fault::StaticM);
        m_StaticDefCount = defs->Size();
    }
    struct DefsScope
    {
        const StaticDefs*& m_Slot;
        const StaticDefs* m_Outer;
        DefsScope(const StaticDefs*& slot, const StaticDefs* mine) : m_Slot(slot), m_Outer(std::exchange(slot, mine))
        {
        }
        DefsScope(const DefsScope&) = delete;
        auto operator=(const DefsScope&) -> DefsScope& = delete;
        ~DefsScope()
        {
            m_Slot = m_Outer;
        }
    } const k_DefsScope(m_StepDefs, defs ? &*defs : nullptr);
    const size_t k_Count = graph.m_Blocks.size();
    std::vector<std::optional<State>> entry(k_Count);
    std::vector<std::vector<std::optional<State>>> outs(k_Count);
    std::vector<bool> queued(k_Count, false);
    std::priority_queue<std::pair<uint32_t, uint32_t>, std::vector<std::pair<uint32_t, uint32_t>>, std::greater<>> work;
    auto enqueue = [&](uint32_t block)
    {
        if (!queued[block] && k_Rank[block] != UINT32_MAX)
        {
            queued[block] = true;
            work.emplace(k_Rank[block], block);
        }
    };
    // sp6i slice 2 (D422): shared loop-head phis under the sparse engine. Guard:
    // the head's entry edge brings the owner's phi (or the owner's entry handle,
    // before its phi is made), else the head keeps its own phi (exact either way;
    // sharing saves the per-(head, symbol) versions that made nloops3 quadratic).
    // Declared before join_keys, which points at it, so it outlives the key.
    std::optional<ShareForest> share;
    const auto k_Heads = std::count_if(graph.m_Blocks.begin(), graph.m_Blocks.end(),
                                       [](const auto& block)
                                       {
                                           return block.m_LoopHead;
                                       });
    auto sharedOwner = [&](const JoinKey& key, int slot) -> uint32_t
    {
        const uint32_t k_H = key.m_Block;
        const uint32_t k_O = share->Owner(k_H, slot);
        if (k_O == k_H)
        {
            return k_H;
        }
        const auto k_HPreds = graph.BlockPredecessors(k_H);
        const auto& edge = k_HPreds[0];
        if (edge.m_Index >= outs[edge.m_From].size() || !outs[edge.m_From][edge.m_Index])
        {
            return k_H;
        }
        const Local* in = outs[edge.m_From][edge.m_Index]->Local(slot);
        const RefRegions::Handle k_X = in ? in->m_Value.m_References.Region() : nullptr;
        if (!k_X)
        {
            return k_H;
        }
        if (k_X == CurrentRefRegions()->FindPhi({k_O, slot}))
        {
            ++m_SharedJoins;
            return k_O;
        }
        const Local* at = entry[k_O] ? entry[k_O]->Local(slot) : nullptr;
        if (at && at->m_Value.m_References.Region() == k_X)
        {
            ++m_SharedJoins;
            return k_O;
        }
        return k_H;
    };
    JoinKey joinKeys; // sp6e3: keyed join context (defer-argument slots
                      // numbered per body)
    if (CurrentRefRegions() && !ShareDisabled() && k_Heads >= 2)
    { // sharing needs a nest
        {
            const MeterPause k_Pause;
            MayDefs classes(m_Function, m_Program);
            const StaticDefs k_Rows(classes, graph, false);
            share.emplace(graph, k_Rows);
        }
        {
            const SiteScope k_SiteScope(Site::Region);
            Charge(share->m_Units);
        }
        joinKeys.m_OwnerContext = &sharedOwner;
        joinKeys.m_Owner = [](const void* context, const JoinKey& key, int slot)
        {
            return (*static_cast<const decltype(sharedOwner)*>(context))(key, slot);
        };
    }
    // D410 (sp6e5 pulled into sp6e3): under the sparse engine the crosscheck is
    // oracle-first (the dense pass runs first, its fixpoint entries are compared
    // at this one's fixpoint).
    std::vector<std::optional<State>> oracle;
    const bool k_OracleFirst = m_Engine == Agni::Borrow::Engine::Sparse && SparseCrosscheck();
    if (k_OracleFirst)
    {
        ++m_OracleRuns;
        oracle = OraclePass(start);
        if (BorrowAborted())
        {
            return;
        }
    }
    std::optional<State> initial = std::move(start);
    // Sparse engine (sp6 §4): the worklist below is phase 1, checks off; once it
    // drains, phase 2 re-runs every reached block once in RPO on its fixpoint
    // entry with the checks on. Outs equal to phase 1's -> done (accept needs a
    // clean pass). Different (a stale region snapshot; never with eager sets) ->
    // keep the new outs, enqueue the successors and resume phase 1, then validate
    // again.
    const bool k_Phased = m_Engine == Agni::Borrow::Engine::Sparse;
    std::vector<uint32_t> order;
    if (k_Phased)
    {
        m_RegionChecks = false;
        for (uint32_t block = 0; block < k_Count; ++block)
        {
            if (k_Rank[block] != UINT32_MAX)
            {
                order.push_back(block);
            }
        }
        std::sort(order.begin(), order.end(),
                  [&](uint32_t a, uint32_t b)
                  {
                      return k_Rank[a] < k_Rank[b];
                  });
    }
    const auto k_Validate = [&]
    {
        if (!k_Phased)
        {
            return false;
        }
        m_RegionChecks = true;
        bool stale = false;
        std::vector<std::optional<State>> again;
        for (const uint32_t k_At : order)
        {
            if (BorrowAborted())
            {
                return false;
            }
            if (!entry[k_At])
            {
                continue;
            }
            ++m_Phase2Runs;
            Transfer(graph, graph.m_Blocks[k_At], *entry[k_At], again);
            if (BorrowAborted())
            {
                return false;
            }
            if (again != outs[k_At])
            {
                stale = true;
                outs[k_At] = std::move(again);
                const auto k_Succs = graph.BlockSuccessors(k_At);
                for (size_t i = 0; i < k_Succs.size(); ++i)
                {
                    if (outs[k_At][i])
                    {
                        enqueue(k_Succs[i]);
                    }
                }
            }
        }
        if (!stale)
        {
            return false;
        }
        ++m_Validations;
        m_RegionChecks = false;
        return true;
    };
    enqueue(0);
    while (!work.empty() || k_Validate())
    {
        if (BorrowAborted())
        {
            return;
        }
        if (work.empty())
        {
            continue; // stale outs that fed no successor: the next pass is clean
        }
        const uint32_t k_At = work.top().second;
        work.pop();
        queued[k_At] = false;
        const auto& block = graph.m_Blocks[k_At];
        struct Keyed
        { // sp6e3: this block's entry joins are keyed phis (sparse
          // only)
            explicit Keyed(JoinKey* key, uint32_t at, bool head)
            {
                if (key)
                {
                    key->m_Block = at;
                    key->m_Head = head;
                    CurrentJoinKey() = key;
                    CurrentRefRegions()->BeginJoin(); // D411: n-ary non-head phis
                }
            }
            Keyed(const Keyed&) = delete;
            auto operator=(const Keyed&) -> Keyed& = delete;
            ~Keyed()
            {
                if (CurrentJoinKey())
                { // a throw mid-join: drop what it gathered (end_join
                  // charges)
                    CurrentRefRegions()->AbandonJoin();
                }
                CurrentJoinKey() = nullptr;
            }
        };
        std::optional<Keyed> keyed;
        keyed.emplace(CurrentRefRegions() ? &joinKeys : nullptr, k_At, block.m_LoopHead);
        std::optional<State> joined;
        Span joinSpan{};
        const auto k_FindBlockSpan = [&](uint32_t blockId) -> Span
        {
            for (const auto& step : graph.BlockSteps(blockId))
            {
                if (step.m_Stmt && step.m_Stmt->m_Span.m_End > step.m_Stmt->m_Span.m_Start)
                {
                    return step.m_Stmt->m_Span;
                }
                if (step.m_Arm && step.m_Arm->m_Span.m_End > step.m_Arm->m_Span.m_Start)
                {
                    return step.m_Arm->m_Span;
                }
            }
            return {};
        };
        joinSpan = k_FindBlockSpan(k_At);
        if (joinSpan.m_End <= joinSpan.m_Start)
        {
            for (const uint32_t k_Succ : graph.BlockSuccessors(k_At))
            {
                joinSpan = k_FindBlockSpan(k_Succ);
                if (joinSpan.m_End > joinSpan.m_Start)
                {
                    break;
                }
            }
        }
        const uint64_t k_JoinBefore = BorrowWork();
        if (k_At == 0)
        {
            joined = std::move(initial);
            initial.reset();
        }
        for (const auto& edge : graph.BlockPredecessors(k_At))
        {
            if (BorrowAborted())
            {
                break;
            }
            ++m_ForwardScans;
            if (edge.m_Index >= outs[edge.m_From].size() || !outs[edge.m_From][edge.m_Index])
            {
                continue;
            }
            const auto& out = *outs[edge.m_From][edge.m_Index];
            joined = joined ? Unite(std::move(*joined), out) : out;
        }
        if (!BorrowAborted() && block.m_LoopHead && entry[k_At] && joined)
        {
            joined = Unite(*entry[k_At], *joined);
        }
        if (CurrentJoinKey())
        {
            if (BorrowAborted())
            {
                CurrentRefRegions()->AbandonJoin();
            }
            else
            {
                CurrentRefRegions()->EndJoin();
            }
        }
        keyed.reset();
        if (BorrowAborted())
        {
            RecordStatementWork(joinSpan, k_JoinBefore);
            return;
        }
        if (!joined)
        {
            RecordStatementWork(joinSpan, k_JoinBefore);
            continue;
        }
        if (share && !entry[k_At])
        { // sp6i (D422): the owner head's anticipated phis
            if (const auto* owned = share->Owned(k_At))
            {
                for (const int k_Symbol : *owned)
                {
                    if (joined->Local(k_Symbol))
                    {
                        auto& references = joined->LocalMut(k_Symbol).m_Value.m_References;
                        references.Anticipate(k_At, k_Symbol);
                        NoteHolder(references, k_Symbol, Agni::Borrow::NoteSite::JoinLocal);
                    }
                }
            }
        }
        if (entry[k_At])
        {
            const SiteScope k_EdgeScope(Site::Edge);
            if (*entry[k_At] == *joined)
            {
                RecordStatementWork(joinSpan, k_JoinBefore);
                continue;
            }
        }
        RecordStatementWork(joinSpan, k_JoinBefore);
        entry[k_At] = std::move(joined);
        ++m_ForwardRuns;
        const auto k_AtSuccs = graph.BlockSuccessors(k_At);
        m_ForwardSteps += block.m_StepCount;
        Transfer(graph, block, *entry[k_At], outs[k_At]);
        if (BorrowAborted())
        {
            return;
        }
        for (size_t i = 0; i < k_AtSuccs.size(); ++i)
        {
            if (outs[k_At][i])
            {
                enqueue(k_AtSuccs[i]);
            }
        }
    }
    if (!BorrowAborted() && k_OracleFirst && !oracle.empty())
    {
        OracleVerify(graph, entry, oracle);
    }
    if (m_OracleSink)
    {
        *m_OracleSink = std::move(entry);
    }
}

auto BorrowChecker::OraclePass(const State& start) -> std::vector<std::optional<State>>
{
    // On the meter with the body's budget (unbounded otherwise on the E0002
    // shapes); the units it spends are taken back after. Out of budget -> no
    // oracle.
    const uint64_t k_Work = BorrowWork();
    const auto k_Sites = SiteUnits();
    State eager = start;
    std::vector<int> ids;
    eager.ForEachLocal(
        [&](int id, const Local&)
        {
            ids.push_back(id);
        });
    for (const int k_Id : ids)
    {
        auto& references = eager.LocalMut(k_Id).m_Value.m_References;
        references = references.Frozen();
    }
    BorrowFacts* facts = BorrowFactsSink();
    const size_t k_Moves = facts ? facts->m_Moves.size() : 0;
    const size_t k_Uses = facts ? facts->m_Uses.size() : 0;
    const size_t k_Diagnostics = m_Source.m_Diagnostics.size();
    const size_t k_Warnings = m_Source.m_Warnings.size();
    auto savedStatementWork = m_StatementWork;
    const auto k_Counters = std::tuple(m_ForwardRuns, m_ForwardSteps, m_ForwardScans, m_PruneScans, m_EndLocals,
                                       m_Phase2Runs, m_Validations, m_ExitHits, m_ExitMisses, ReviveCount(), m_Scope);
    std::vector<std::optional<State>> entries;
    bool missed = false;
    auto index = m_PlaceIndex;
    auto origins = m_ReturnedOrigins;
    // exit_drop (the only exit_memo writer) is the sparse engine's: the dense
    // pass leaves it
    const size_t k_MemoSize = m_ExitMemo.size();
    const uint64_t k_MemoIds = m_ExitMemoIds;
    const size_t k_LoanMark = m_Loans.size();
    struct Dense
    {
        BorrowChecker& m_Self;
        RefRegions* m_Regions = std::exchange(CurrentRefRegions(), nullptr);
        bool m_Masked = std::exchange(StaleMasked(), false);
        explicit Dense(BorrowChecker& self, std::vector<std::optional<State>>& sink) : m_Self(self)
        {
            self.m_Engine = Agni::Borrow::Engine::Dense;
            self.m_OracleSink = &sink;
        }
        Dense(const Dense&) = delete;
        auto operator=(const Dense&) -> Dense& = delete;
        ~Dense()
        {
            m_Self.m_Engine = Agni::Borrow::Engine::Sparse;
            m_Self.m_OracleSink = nullptr;
            CurrentRefRegions() = m_Regions;
            StaleMasked() = m_Masked;
        }
    };
    {
        // sp6h: its memo fills (set unions / differences) are taken back with its
        // units.
        const BorrowUndo::MemoUndoScope k_Undo;
        const Dense k_ScopeDense(*this, entries);
        Forward(std::move(eager));
        if (BorrowAbort() == BorrowAbort::WorkBudget)
        {
            BorrowAbort() = BorrowAbort::None;
            entries.clear();
        }
        else if (BorrowAbort() == BorrowAbort::AddressedMiss)
        {
            BorrowAbort() = BorrowAbort::None;
            entries.clear();
            missed = true;
        }
        else if (BorrowAbort() == BorrowAbort::Stopped)
        {
            entries.clear();
            if (m_Source.m_Diagnostics.size() > k_Diagnostics && m_Source.m_Diagnostics.back().m_Code == "E9000")
            {
                // Internal error propagates with recorded diagnostics intact.
                return entries;
            }
            BorrowAbort() = BorrowAbort::None;
        }
    }
    if (!missed)
    {
        BorrowWork() = k_Work; // a miss keeps them: the partial before the rerun (D403)
        SiteUnits() = k_Sites;
    }
    std::tie(m_ForwardRuns, m_ForwardSteps, m_ForwardScans, m_PruneScans, m_EndLocals, m_Phase2Runs, m_Validations,
             m_ExitHits, m_ExitMisses, ReviveCount(), m_Scope) = k_Counters;
    m_RegionChecks = true;
    m_StatementWork = std::move(savedStatementWork);
    m_Source.m_Diagnostics.erase(m_Source.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(k_Diagnostics),
                                 m_Source.m_Diagnostics.end());
    m_Source.m_Warnings.erase(m_Source.m_Warnings.begin() + static_cast<std::ptrdiff_t>(k_Warnings),
                              m_Source.m_Warnings.end());
    if (facts)
    {
        facts->m_Moves.erase(facts->m_Moves.begin() + static_cast<std::ptrdiff_t>(k_Moves), facts->m_Moves.end());
        facts->m_Uses.erase(facts->m_Uses.begin() + static_cast<std::ptrdiff_t>(k_Uses), facts->m_Uses.end());
    }
    if (missed)
    {
        // D188: record addressed miss after restoring oracle state so check_body
        // reruns the body dense now, not over the oracle's partial state.
        BorrowAbort() = BorrowAbort::AddressedMiss;
        return entries;
    }
    m_PlaceIndex = std::move(index);
    m_ReturnedOrigins = std::move(origins);
    if (m_ExitMemo.size() != k_MemoSize || m_ExitMemoIds != k_MemoIds)
    {
        FailBorrow(m_Source, "E9000", "internal error: the dense oracle pass wrote the exit memo", m_Function.m_Span);
        return entries;
    }
    m_OracleLoans = std::min(m_OracleLoans, k_LoanMark); // a later forward() keeps the marks
    m_OracleIndexed.resize(m_Loans.size() - m_OracleLoans, false);
    return entries;
}

void BorrowChecker::OracleVerify(const BorrowCfg::Forward& graph, const std::vector<std::optional<State>>& entry,
                                 const std::vector<std::optional<State>>& oracle)
{
    const MeterPause k_Pause;
    auto fail = [&](uint32_t at, int id)
    {
        FailBorrow(m_Source, "E9000",
                   "internal error: sparse engine differs from the dense oracle "
                   "at block " +
                       std::to_string(at) + " for symbol " + std::to_string(id),
                   m_Function.m_Span);
    };
    // Field by field (a Local copy per check cost more than the passes): every
    // Local and Value field, references materialized.
    auto same = [](const Local& a, const Local& b)
    {
        const Value& x = a.m_Value;
        const Value& y = b.m_Value;
        return a.m_Status == b.m_Status && a.m_Scope == b.m_Scope && a.m_TaskExecutor == b.m_TaskExecutor &&
               a.m_PendingResults == b.m_PendingResults && a.m_MovedFields == b.m_MovedFields &&
               a.m_MoveSite == b.m_MoveSite && x.m_Absences == y.m_Absences && x.m_Moves == y.m_Moves &&
               x.m_Results == y.m_Results && x.m_Tags == y.m_Tags && x.m_Terminal == y.m_Terminal &&
               x.m_References.Frozen() == y.m_References.Frozen() && a.m_Type == b.m_Type;
    };
    for (uint32_t at = 0; at < graph.m_Blocks.size() && at < oracle.size(); ++at)
    {
        if (BorrowAborted())
        {
            return;
        }
        const auto& mineEntry = entry[at];
        const auto& oracleEntry = oracle[at];
        const bool k_Mine = mineEntry.has_value() && mineEntry->Reachable();
        const bool k_Theirs = oracleEntry.has_value() && oracleEntry->Reachable();
        if (k_Mine != k_Theirs)
        {
            fail(at, -1);
            return;
        }
        if (!k_Mine)
        {
            continue;
        }
        uint32_t point = BorrowSsa::k_None;
        for (const auto& step : graph.BlockSteps(at))
        {
            point = RecordPoint(step);
            if (point != BorrowSsa::k_None)
            {
                break;
            }
        }
        if (point == BorrowSsa::k_None)
        {
            continue;
        }
        const auto k_Compare = [&](const State& a, const State& b)
        {
            a.ForEachLocal(
                [&](int id, const Local& local)
                {
                    if (BorrowAborted() || !m_Liveness->Live(id, point))
                    {
                        return;
                    }
                    const Local* other = b.Local(id);
                    if (!other || !same(local, *other) || m_Policy.m_Fault == Agni::Borrow::Fault::Oracle)
                    {
                        fail(at, id);
                    }
                });
        };
        if (!mineEntry.has_value() || !oracleEntry.has_value())
        {
            continue;
        }
        k_Compare(*mineEntry, *oracleEntry);
        if (BorrowAborted())
        {
            return;
        }
        k_Compare(*oracleEntry, *mineEntry);
    }
}

void BorrowChecker::ComputeLiveness()
{
    const SiteScope k_SiteScope(Site::Edge);
    BorrowCfg::BuildInto(*m_Function.m_Body, m_Cfg);
    // D401: a reference parameter's signature loans root at the parameter, so a
    // reborrow through it takes a loan there; A holds those parameters too.
    auto& addressed = m_Cfg.m_Addressed;
    for (const auto& parameter : m_Function.m_Parameters)
    {
        if (parameter.m_Type.ContainsBorrow())
        {
            addressed.insert(std::lower_bound(addressed.begin(), addressed.end(), parameter.m_Symbol),
                             parameter.m_Symbol);
        }
    }
    addressed.erase(std::unique(addressed.begin(), addressed.end()), addressed.end());
    if (m_Engine == Agni::Borrow::Engine::Sparse && m_Policy.m_Fault == Agni::Borrow::Fault::Addressed)
    {
        addressed.clear(); // test fault: A = {} (D188)
    }
    m_Liveness.emplace(m_Cfg, Charge);
    const auto& work = m_Liveness->m_Work;
    if (LivenessWorkReport())
    {
        std::cerr << "liveness-work " << m_Function.m_Name << " blocks=" << work.m_Blocks
                  << " instructions=" << work.m_Instructions << " loops=" << work.m_Loops << " visits=" << work.m_Visits
                  << " transfers=" << work.m_Transfers << " intervals=" << work.m_Intervals
                  << " deaths=" << work.m_Deaths << " versions=" << work.m_Versions << " phis=" << work.m_Phis
                  << " units=" << work.m_Units << " exit_rows=" << work.m_ExitRows
                  << " exit_points=" << work.m_ExitPoints << "\n";
    }
    if (!BorrowAborted() && CloseCheck())
    {
        m_Liveness->Check();
    }
}

void BorrowChecker::Analyse()
{
    // Sized before anything here can throw (liveness internal errors, the meter):
    // the E0210 destructor pass indexes [0] of every body, a failed one too.
    // Cancellation replay must preserve the transitive replacement facts
    // computed from the original bodies.
    if (!m_Cancellation)
    {
        m_Function.m_ReplacesParameters.assign(m_Function.m_Parameters.size(), false);
        m_Function.m_ReplacementSpans.resize(m_Function.m_Parameters.size());
        m_Function.m_ReplacementCalls.clear();
    }
    const uint64_t k_BeforeLiveness = BorrowWork();
    ComputeLiveness();
    const uint64_t k_AfterLiveness = BorrowWork();
    if (k_AfterLiveness > k_BeforeLiveness)
    {
        m_LivenessWork += k_AfterLiveness - k_BeforeLiveness;
    }
    if (BorrowAborted())
    {
        return;
    }
    State state;
    m_CarriedParameters.clear();
    m_CarriedNested.clear();
    m_ValueLoanParameter.clear();
    m_BorrowedCarried.clear();
    m_ReturnedInputOf.clear();
    m_GenericResults.Storage(m_Function.m_Result);
    for (size_t index = 0; index < m_Function.m_Parameters.size(); ++index)
    {
        if (BorrowAborted())
        {
            return;
        }
        const auto& parameter = m_Function.m_Parameters[index];
        m_GenericResults.Storage(parameter.m_Type);
        if (BorrowAborted())
        {
            return;
        }
        m_ParameterRoots[Root::Parameter(parameter.m_Symbol)] = index;
        auto value = Unknown(parameter.m_Type);
        if (BorrowAborted())
        {
            return;
        }
        if (m_Cancellation)
        {
            CheckRollback(parameter.m_Type, value.m_Results, parameter.m_Span, k_BeforePoll, parameter.m_Symbol);
            if (BorrowAborted())
            {
                return;
            }
        }
        if (parameter.m_Type.ContainsBorrow())
        {
            std::vector<std::pair<Projection, Type::Form>> paths;
            BorrowPaths(parameter.m_Type, {}, paths);
            if (BorrowAborted())
            {
                return;
            }
            // R4b b6: a ref struct's borrowed fields name distinct referents (the
            // caller made them non-conflicting), so each loan roots at its own field
            // path.
            const bool k_Fields = parameter.m_Type.ContainsRefStruct();
            for (auto& [at, kind] : paths)
            {
                Path path{Root::Parameter(parameter.m_Symbol), k_Fields ? at : Projection{}};
                int id = NextLoan(parameter.m_Span);
                if (BorrowAborted())
                {
                    return;
                }
                AddLoan({std::move(path), kind == Type::Form::MutableReference, parameter.m_Span}, true);
                if (BorrowAborted())
                {
                    return;
                }
                m_ValueLoanParameter[id] = index;
                value.m_References.Add({id, {id}, std::move(at)});
            }
        }
        if (parameter.m_Type.Reference() && parameter.m_Type.m_Element->ContainsBorrow())
        {
            // R4b b7 (D745): `self: &mut Tokens` -- the referent's loans are distinct
            // referents reached through the parameter's loan (their parent), so
            // reading `self.p` yields them and the outer loan never conflicts with
            // them.
            if (value.m_References.Empty())
            {
                return;
            }
            const int k_Outer = value.m_References.Def().begin()->m_Loan;
            std::vector<std::pair<Projection, Type::Form>> inner;
            BorrowPaths(*parameter.m_Type.m_Element, {}, inner);
            if (BorrowAborted())
            {
                return;
            }
            auto& carried = m_CarriedParameters[parameter.m_Symbol];
            const auto k_Child = [&](int parent, int id)
            {
                if (m_ChildEdges
                        .insert((static_cast<uint64_t>(static_cast<uint32_t>(parent)) << 32u) |
                                static_cast<uint32_t>(id))
                        .second)
                {
                    m_LoanChildren[parent].push_back(id);
                }
            };
            for (auto& [at, kind] : inner)
            {
                Projection fields{k_CarriedLoans};
                fields.insert(fields.end(), at.begin(), at.end());
                const bool k_Exclusive =
                    kind == Type::Form::MutableReference && parameter.m_Type.m_Form == Type::Form::MutableReference;
                int id = NextLoan(parameter.m_Span);
                if (BorrowAborted())
                {
                    return;
                }
                AddLoan({{Root::Parameter(parameter.m_Symbol), fields}, k_Exclusive, parameter.m_Span}, true);
                if (BorrowAborted())
                {
                    return;
                }
                k_Child(k_Outer, id);
                // DF.3b slice 5 (D767): a reference field whose referent carries loans
                // (`f: &F` / `f: &mut F` in a closure env) gets a second carried level.
                const Type& held = ReferenceType(*parameter.m_Type.m_Element, at);
                if (BorrowAborted())
                {
                    return;
                }
                if (held.Reference() && held.m_Element->ContainsBorrow())
                {
                    std::vector<std::pair<Projection, Type::Form>> nested;
                    BorrowPaths(*held.m_Element, {}, nested);
                    if (BorrowAborted())
                    {
                        return;
                    }
                    for (auto& [below, form] : nested)
                    {
                        Projection deeper = fields;
                        deeper.push_back(k_CarriedLoans);
                        deeper.insert(deeper.end(), below.begin(), below.end());
                        int innerId = NextLoan(parameter.m_Span);
                        if (BorrowAborted())
                        {
                            return;
                        }
                        AddLoan({{Root::Parameter(parameter.m_Symbol), std::move(deeper)},
                                 k_Exclusive && form == Type::Form::MutableReference,
                                 parameter.m_Span},
                                true);
                        if (BorrowAborted())
                        {
                            return;
                        }
                        k_Child(id, innerId);
                        m_CarriedNested[parameter.m_Symbol].push_back(
                            {at, {innerId, {innerId, id, k_Outer}, std::move(below)}});
                    }
                }
                carried.push_back({id, {id, k_Outer}, std::move(at)});
            }
        }
        Store(state, parameter.m_Symbol, parameter.m_Type, std::move(value), m_Scope, parameter.m_Span);
        if (BorrowAborted())
        {
            return;
        }
        if (index == 0 && m_Function.m_LinearConsumer)
        {
            // DF.4a (D-DF2): a consumer ends `self` (its success exits drop it
            // normally); obligations its fields hold stay.
            auto& pending = state.LocalMut(parameter.m_Symbol).m_PendingResults;
            ExpandToward(pending, {}, true);
            pending.EraseIf(
                [](const Projection& at)
                {
                    return at.empty();
                });
        }
    }
    Forward(std::move(state));
    if (BorrowAborted())
    {
        return;
    }
    if (LivenessWorkReport())
    {
        std::cerr << "forward-work " << m_Function.m_Name << " runs=" << m_ForwardRuns << " steps=" << m_ForwardSteps
                  << " scans=" << m_ForwardScans << " prune_scans=" << m_PruneScans << " end_locals=" << m_EndLocals
                  << " phase2=" << m_Phase2Runs << " validations=" << m_Validations << " units=" << BorrowWork()
                  << " tables="
                  << m_IdTable.Footprint() + m_LoanTable.Footprint() + m_PlaceIndex.Footprint() + m_ExitMemoIds +
                         m_RegionTable.Footprint() + m_PermitMemo.size() + m_EscapeMemo.size()
                  << " regions=" << m_RegionTable.Footprint() << " exit_hits=" << m_ExitHits
                  << " exit_misses=" << m_ExitMisses << " revives=" << ReviveCount()
                  << " addressed_misses=" << m_AddressedMisses << " static_defs=" << m_StaticDefCount
                  << " pools=" << m_IdTable.Footprint() + m_LoanTable.Footprint() + m_PlaceIndex.Footprint()
                  << " dovetail_h=" << DovetailCounts().m_H << " dovetail_c=" << DovetailCounts().m_C
                  << " dovetail_cut_units=" << DovetailCounts().m_CutUnits << " shared_joins=" << m_SharedJoins
                  << " oracle_runs=" << m_OracleRuns << " site_other=" << SiteUnits()[static_cast<size_t>(Site::Other)]
                  << " site_version=" << SiteUnits()[static_cast<size_t>(Site::Version)]
                  << " site_edge=" << SiteUnits()[static_cast<size_t>(Site::Edge)]
                  << " site_interval=" << SiteUnits()[static_cast<size_t>(Site::Interval)]
                  << " site_region=" << SiteUnits()[static_cast<size_t>(Site::Region)]
                  << " site_hashcons_nodes=" << m_IdTable.Footprint() + m_LoanTable.Footprint() << "\n";
        DovetailCounts() = {};
    }
}

} // namespace Agni::BorrowInternal
