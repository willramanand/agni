#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/Places.hpp"
#include "borrow/Sparse.hpp"
#include "borrow/Ssa.hpp"
#include "borrow/Undo.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

void BorrowChecker::ExitDrop(const State& state, uint32_t h, uint32_t c, uint32_t point, uint64_t& walked,
                             IdSet& dropped)
{
    if (!m_Liveness.has_value())
    {
        return;
    }
    const auto k_Plain = m_Liveness->FullPlain(h);
    if (k_Plain.begin() == k_Plain.end())
    {
        return; // nothing live through h outside A: no walk, no entry (as before
                // the memo)
    }
    const uint64_t k_Key = (uint64_t{h} << 32u) | c;
    auto found = m_ExitMemo.find(k_Key);
    if (found == m_ExitMemo.end())
    {
        IdSet dead;
        uint64_t ids = 0;
        uint64_t held = 0;
        for (const int k_Id : k_Plain)
        {
            ++ids;
            if (!m_Liveness->Live(k_Id, c))
            {
                dead.Insert(k_Id);
                ++held;
            }
        }
        walked += std::max<uint64_t>(ids, 1);
        ++m_ExitMisses;
        BorrowUndo::NoteValue(m_ExitMemoIds);
        BorrowUndo::NoteFill(m_ExitMemo, k_Key);
        m_ExitMemoIds += std::max<uint64_t>(held, 1);
        found = m_ExitMemo.emplace(k_Key, dead).first;
    }
    else
    {
        ++walked;
        ++m_ExitHits;
    }
    const IdSet& dead = found->second;
    if (CloseCheck() && m_Liveness.has_value())
    { // D == the explicit filter at the point (D187
      // exactness)
        IdSet explicitDead;
        for (const int k_Id : k_Plain)
        {
            if (!m_Liveness->Live(k_Id, point))
            {
                explicitDead.Insert(k_Id);
            }
        }
        if (!(explicitDead == dead))
        {
            FailBorrow(m_Source, "E9000", "internal error: exit memo differs from the explicit drops",
                       m_Function.m_Span);
            return;
        }
    }
    if (dead.Empty())
    {
        return;
    }
    if (BorrowSparse::Writes())
    { // static-defs write log: one death per
      // dropped holder
        for (const int k_Id : dead)
        {
            const auto* local = state.Local(k_Id);
            if (local && !local->m_Value.m_References.Empty() && state.Borrowers().Contains(k_Id))
            {
                BorrowSparse::Died(k_Id);
            }
        }
    }
    dropped.Merge(dead); // prune's one index minus (a unite with an empty set is free)
}

void BorrowChecker::Prune(State& state, uint32_t point)
{
    const SiteScope k_SiteScope(Site::Version);
    if (point == BorrowSsa::k_None)
    {
        return; // L7.7: `defer` statements prune at the enclosing exit's
                // Step::Prune
    }
    if (state.Borrowers().Empty())
    {
        state.ClearTouched();
        return;
    }
    IdSet dropped;
    uint64_t walked = 0;
    auto visit = [&](int id)
    {
        ++walked;
        if (m_Liveness->Live(id, point))
        {
            return;
        }
        const auto* local = state.Local(id);
        // D404: a stale holder (sparse, outside A, already dropped from the index)
        // is what the old clear left behind: nothing to drop. Re-dropping it per
        // later death / touch cost IdSet inserts + index minus (chain +5% units).
        if (local && !local->m_Value.m_References.Empty() &&
            (m_Engine != Agni::Borrow::Engine::Sparse || m_Liveness->Addressed(id) || state.Borrowers().Contains(id)))
        {
            // sp6d4 (D186): the sparse engine drops a holder outside A from the index
            // only; its references stay as stale storage the view masks (unite,
            // local_mut, ==), so the trie is not unshared per death. A loan root (A)
            // keeps the clear: loan paths read its references without the index.
            if (m_Engine != Agni::Borrow::Engine::Sparse || m_Liveness->Addressed(id))
            {
                state.LocalMut(id).m_Value.m_References.Clear();
            }
            BorrowSparse::Died(id);
            dropped.Insert(id);
        }
        else if (state.Borrowers().Contains(id))
        {
            dropped.Insert(id);
        }
    };
    if (point == BorrowSsa::k_None)
    {
        for (const int k_Id : state.Borrowers())
        {
            visit(k_Id);
        }
    }
    else if (m_Liveness.has_value())
    {
        m_Liveness->ForEachEdgeDeath(point, visit);
        m_Liveness->ForEachExit(point,
                                [&](uint32_t h, uint32_t c)
                                {
                                    // Dense clears each dead holder; an operand prune logs its drops
                                    // (prune_log): both walk the plain list per id. Sparse elsewhere: the
                                    // memo (sp6d5).
                                    if (m_Engine != Agni::Borrow::Engine::Sparse || m_PruneLog)
                                    {
                                        for (const int k_Id : m_Liveness->FullPlain(h))
                                        {
                                            visit(k_Id);
                                        }
                                    }
                                    else
                                    {
                                        ExitDrop(state, h, c, point, walked, dropped);
                                    }
                                    for (const int k_Id : m_Liveness->FullAddressed(h))
                                    {
                                        visit(k_Id);
                                    }
                                });
        for (const int k_Id : state.Touched())
        {
            visit(k_Id);
        }
    }
    state.ClearTouched();
    Charge(walked);
    m_PruneScans += walked;
    if (!dropped.Empty())
    {
        state.DropBorrowers(dropped);
        if (m_PruneLog)
        {
            m_PruneLog->insert(m_PruneLog->end(), dropped.begin(), dropped.end());
        }
    }
    if (CloseCheck() && m_Liveness.has_value())
    {
        for (const int k_Id : state.Borrowers())
        {
            const auto* local = state.Local(k_Id);
            if (local && !local->m_Value.m_References.Empty() && !m_Liveness->Live(k_Id, point))
            {
                FailBorrow(m_Source, "E9000", "internal error: prune kept a dead holder: " + RootName(LocalRoot(k_Id)),
                           m_Function.m_Span);
                return;
            }
        }
    }
}

void BorrowChecker::Close(State& state, int level, const int* symbols, size_t count)
{
    const SiteScope k_SiteScope(Site::Version);
    if (BorrowAborted() || !state.Reachable())
    {
        return;
    }
    state.DropDeferredIf(
        [&](const Deferred& action)
        {
            return action.m_Scope >= level;
        });
    bool loaned = false;
    IdSet holders;
    IdSet results;             // erased locals in the holder / pending index
    std::vector<Root> closing; // sp6g2: the close C candidates' roots
    for (size_t i = 0; i < count; ++i)
    {
        const int k_Id = symbols[i];
        const auto* local = state.Local(k_Id);
        if (!local || local->m_Scope < level)
        {
            continue;
        }
        if (!local->m_PendingResults.Empty())
        {
            if (AnyResult(local->m_Type, local->m_PendingResults))
            {
                FailBorrow(m_Source, "E0301",
                           "a result leaves its scope without being handled or "
                           "explicitly discarded",
                           m_Function.m_Span);
                return;
            }
            if (AbandonPaths(local->m_Type, local->m_PendingResults))
            {
                FailLinear(*local, "a linear value leaves its scope without being consumed", m_Function.m_Span, k_Id,
                           "leave-scope");
                return;
            }
        }
        DropAccess(*local, state, std::nullopt);
        if (BorrowAborted())
        {
            return;
        }
        loaned = loaned || m_PlaceIndex.Loaned(LocalRoot(k_Id));
        if (HSide())
        {
            closing.push_back(LocalRoot(k_Id));
        }
        state.EraseLocal(k_Id);
        if (state.Borrowers().Contains(k_Id))
        {
            holders.Insert(k_Id);
        }
        if (state.Pending().Contains(k_Id))
        {
            results.Insert(k_Id);
        }
    }
    if (!holders.Empty())
    { // one difference, not one erase per closing local
        state.DropBorrowers(holders);
    }
    if (!results.Empty())
    {
        state.DropPending(results);
    }
    state.ClearHeld();
    if (!m_RegionChecks)
    {
        return; // phase 1 (sparse): the E0204 scan and its hook run in phase 2
    }
    if (!loaned)
    {
        // No loan into a closing local, so none can outlive it. This relies on the
        // scope lists: every root still in the state at `level` is one of `symbols`
        // (inner scopes closed theirs; temporaries and arm payloads are listed too,
        // Notes a4). The test hook re-runs the full scan and turns a skipped E0204
        // into an internal error.
        if (CloseCheck() && m_Liveness.has_value())
        {
            CloseCheckScan(state, level, symbols, count);
            if (BorrowAborted())
            {
                return;
            }
        }
        if (HSide() && SparseCrosscheck())
        {
            // sp6g3 review nit: the hook no longer runs outliving_loan, so the H == C
            // compare it ran there is kept here: the shortcut's answer (none) ==
            // close C.
            const MeterPause k_Pause;
            if (OutlivingC(state, level, closing) != nullptr)
            {
                FailBorrow(m_Source, "E9000",
                           "internal error: the close C query differs from the "
                           "no-loan shortcut (outliving loan)",
                           m_Function.m_Span);
            }
        }
        return;
    }
    const auto* outliving = OutlivingLoan(state, level, closing);
    if (BorrowAborted())
    {
        return;
    }
    if (outliving)
    {
        FailBorrowRule(m_Source, diagnostic_rules::borrow_storage_escape, outliving->m_Span,
                       "a reference would outlive its source storage", "retain-reference",
                       "Keep the owner alive until the last use of this reference.", {},
                       {{"loan", outliving->m_Span, "this borrow survives the end of its source scope"}});
    }
}

void BorrowChecker::CloseCheckScan(const State& state, int level, const int* symbols, size_t count)
{
    for (const int k_Id : HSide() ? ActiveH(state) : Active(state).m_All)
    {
        if (BorrowAborted())
        {
            return;
        }
        const auto& loan = m_Loans.at(static_cast<size_t>(k_Id));
        const auto k_Root = m_RootScopes.find(loan.m_Path.m_Root);
        if (k_Root == m_RootScopes.end() || k_Root->second < level)
        {
            continue;
        }
        if (loan.m_Path.m_Root.IsLocal())
        {
            const int k_Symbol = loan.m_Path.m_Root.Symbol();
            if (!state.Local(k_Symbol) && std::find(symbols, symbols + count, k_Symbol) == symbols + count)
            {
                continue; // closed earlier: dead storage, its escape store raises
                          // E0204
            }
        }
        FailBorrow(m_Source, "E9000",
                   "internal error: scope close skipped a loan that outlives its storage "
                   "(root '" +
                       RootName(loan.m_Path.m_Root) + "')",
                   m_Function.m_Span);
        return;
    }
}

auto BorrowChecker::OutlivingLoan(const State& state, int level, const std::vector<Root>& closing) -> const Loan*
{
    const auto k_HQuery = [&]() -> const Loan*
    {
        for (const int k_Id : HSide() ? ActiveH(state) : Active(state).m_All)
        {
            if (WorkStopped())
            {
                return nullptr;
            }
            Charge(1);
            if (WorkStopped())
            {
                return nullptr;
            }
            const auto& loan = m_Loans.at(static_cast<size_t>(k_Id));
            const auto k_Root = m_RootScopes.find(loan.m_Path.m_Root);
            if (k_Root != m_RootScopes.end() && k_Root->second >= level)
            {
                return &loan;
            }
        }
        return nullptr;
    };
    if (!HSide())
    {
        return k_HQuery();
    }
    // sp6g3b: H and C dovetailed, the first done decides.
    const Loan* found = Dovetail(k_HQuery,
                                 [&]
                                 {
                                     return OutlivingC(state, level, closing);
                                 });
    if (BorrowAborted())
    {
        return nullptr;
    }
    if (SparseCrosscheck())
    {
        const MeterPause k_Pause;
        if (k_HQuery() != found || OutlivingC(state, level, closing) != found)
        {
            if (!BorrowAborted())
            {
                FailBorrow(m_Source, "E9000",
                           "internal error: the close C query differs from the H query "
                           "(outliving loan)",
                           m_Function.m_Span);
            }
            return nullptr;
        }
    }
    return found;
}

} // namespace Agni::BorrowInternal
