#pragma once

// The borrow rules' only window on a flow state (history.md#borrow-sparse sp4,
// D156). Rule code in The borrow checker reads and writes a state through the
// methods below, never its members, so a hook (sp6h static defs; the sp5 sparse
// shadow until sp6j) can observe every def behind the same calls. Dense impl =
// `Dense<Traits>`: borrow/flow_state.h's State, a CoW trie of locals plus the
// per-path lists (holder / pending indexes, held temporaries, defers, prune
// candidates).
//
// Whole-state uses (sp4 inventory, Notes `### sp4`): `for_each_local` (borrower
// debug scan, exit pending scan), `borrowers()` (loan checks, prune, close),
// `pending()` (exit checks), `held()` (active loans, statement temporaries),
// `deferred()` (active loans), `touched()` (prune).
//
// Traits supplies the element types, the work meter and the joins of the parts
// this header does not interpret: Locals (find / at / set / erase / for_each /
// merge / ==), Local, Ids (IdSet), Held, Deferred, charge(units),
// facts(Deferred), join_local(int symbol, Local&, const Local&),
// join_deferred(std::vector<Deferred>&, const std::vector<Deferred>&),
// wrote(id) (each local def the mutators make: the static-defs hook's write
// log), masked() / has_refs(Local) / drop_refs(Local&) (D186 stale-reference
// mask, on under the sparse engine), revived() (a write that cleared a stale
// local's references first: the forward-work `revives` counter).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Agni::BorrowView
{

template <class Traits>
class Dense
{
public:
    using Locals = typename Traits::Locals;
    using LocalEntry = typename Traits::Local;
    using Ids = typename Traits::Ids;
    using HeldEntry = typename Traits::Held;
    using DeferredEntry = typename Traits::Deferred;

    Dense() = default;
    // Copy-on-write (D105): the locals are shared, so a copy costs the lists it
    // duplicates.
    Dense(const Dense& other)
        : m_Storage((Traits::Charge(CopyUnits(other)), other.m_Storage)), m_Borrowers(other.m_Borrowers),
          m_Pending(other.m_Pending), m_Held(other.m_Held), m_Deferred(other.m_Deferred),
          m_Touched((Traits::Charge(other.m_Touched.size()), other.m_Touched)), m_HeldResults(other.m_HeldResults),
          m_Reachable(other.m_Reachable)
    {
    }
    Dense(Dense&&) noexcept = default;
    auto operator=(const Dense& other) -> Dense&
    {
        Dense replacement(other);
        *this = std::move(replacement);
        return *this;
    }
    auto operator=(Dense&&) noexcept -> Dense& = default;

    // Locals. Reads never unshare the CoW trie; local_mut copies the shared path
    // and leaf.
    [[nodiscard]]
    auto Local(int id) const -> const LocalEntry*
    {
        return m_Storage.Find(id);
    }
    [[nodiscard]]
    auto HasLocal(int id) const -> bool
    {
        return m_Storage.Contains(id);
    }
    [[nodiscard]]
    auto LocalAt(int id) const -> const LocalEntry&
    {
        return m_Storage.At(id);
    }
    // D186 revive: under the mask a local the holder index dropped has no
    // references; writing it clears the stale ones first (dense had cleared them
    // at the prune).
    auto LocalMut(int id) -> LocalEntry&
    {
        Traits::Wrote(id);
        if (Traits::Masked())
        {
            const LocalEntry* now = m_Storage.Find(id);
            if (now && Traits::HasRefs(*now) && !m_Borrowers.Contains(id))
            {
                LocalEntry& local = m_Storage.At(id);
                Traits::DropRefs(local);
                Traits::Revived();
                return local;
            }
        }
        return m_Storage.At(id);
    }
    void SetLocal(int id, LocalEntry local)
    {
        Traits::Wrote(id);
        m_Storage.Set(id, std::move(local));
    }
    void EraseLocal(int id)
    {
        Traits::Wrote(id);
        m_Storage.Erase(id);
    }
    // Whole-state: f(symbol, local) in symbol order.
    template <class F>
    void ForEachLocal(F f) const
    {
        m_Storage.ForEach(std::move(f));
    }

    // Holder index: a superset of the locals that may hold references.
    [[nodiscard]]
    auto Borrowers() const -> const Ids&
    {
        return m_Borrowers;
    }
    void AddBorrower(int id)
    {
        m_Borrowers.Insert(id);
    }
    void DropBorrowers(const Ids& ids)
    {
        m_Borrowers = m_Borrowers.Minus(ids);
    }
    // Pending index: a superset of the locals whose pending_results may be
    // non-empty.
    [[nodiscard]]
    auto Pending() const -> const Ids&
    {
        return m_Pending;
    }
    void AddPending(int id)
    {
        m_Pending.Insert(id);
    }
    void DropPending(const Ids& ids)
    {
        m_Pending = m_Pending.Minus(ids);
    }

    // Held temporaries of the statement being checked (a stack).
    [[nodiscard]]
    auto Held() const -> const std::vector<HeldEntry>&
    {
        return m_Held;
    }
    void Hold(HeldEntry held)
    {
        m_Held.push_back(std::move(held));
    }
    template <class It>
    void AppendHeld(It first, It last)
    {
        m_Held.insert(m_Held.end(), std::move(first), std::move(last));
    }
    void TruncateHeld(size_t size)
    {
        m_Held.resize(size);
    }
    void ClearHeld()
    {
        m_Held.clear();
    }
    void SetHeld(std::vector<HeldEntry> held)
    {
        m_Held = std::move(held);
    }
    // Earlier arguments must survive a later `try`. The interned slot set
    // keeps checkpoints constant-size, like the pending-local index.
    struct HeldResultsState
    {
        bool m_Definite = false;
        Ids m_Slots;
        auto operator==(const HeldResultsState&) const -> bool = default;
    };
    [[nodiscard]]
    auto HeldResults() const -> HeldResultsState
    {
        return m_HeldResults;
    }
    void SetHeldResults(HeldResultsState results)
    {
        m_HeldResults = results;
    }

    // Registered defers (site-unique).
    [[nodiscard]]
    auto Deferred() const -> const std::vector<DeferredEntry>&
    {
        return m_Deferred;
    }
    void Defer(DeferredEntry action)
    {
        m_Deferred.push_back(std::move(action));
    }
    template <class P>
    void DropDeferredIf(P predicate)
    {
        std::erase_if(m_Deferred, predicate);
    }

    // Prune candidates besides the point's death list (sp3, D155); not part of
    // the fixpoint.
    [[nodiscard]]
    auto Touched() const -> const std::vector<int>&
    {
        return m_Touched;
    }
    void Touch(int id)
    {
        m_Touched.push_back(id);
    }
    template <class It>
    void TouchAll(It first, It last)
    {
        m_Touched.insert(m_Touched.end(), std::move(first), std::move(last));
    }
    void ClearTouched()
    {
        m_Touched.clear();
    }

    [[nodiscard]]
    auto Reachable() const -> bool
    {
        return m_Reachable;
    }
    void SetReachable(bool reachable)
    {
        m_Reachable = reachable;
    }

    // D189: under the mask the raw storage (stale references included) plus the
    // holder index (interned: one id compare); stricter than the masked view, so
    // it can only cost extra runs.
    auto operator==(const Dense& other) const -> bool
    {
        Traits::Charge(1 + other.m_Held.size() + other.m_Deferred.size());
        return m_HeldResults == other.m_HeldResults && m_Reachable == other.m_Reachable && m_Held == other.m_Held &&
               m_Deferred == other.m_Deferred && (!Traits::Masked() || m_Borrowers == other.m_Borrowers) &&
               m_Storage == other.m_Storage;
    }

    // Joins b into a (D105): locals both share are skipped; join_local charges
    // each pair (and gets the symbol: the sparse engine's keyed join slot,
    // sp6e3). Under the mask (D186) a side that does not index a local adds none
    // of its stale references.
    static auto Unite(Dense a, const Dense& b) -> Dense
    {
        if (!a.m_Reachable)
        {
            return b;
        }
        if (!b.m_Reachable)
        {
            return a;
        }
        Traits::Charge(1 + b.m_Held.size() + a.m_Held.size() + b.m_Deferred.size());
        a.m_HeldResults.m_Definite |= b.m_HeldResults.m_Definite;
        if (!b.m_HeldResults.m_Slots.Empty())
        {
            a.m_HeldResults.m_Slots.Merge(b.m_HeldResults.m_Slots);
        }
        if (!a.m_Deferred.empty() || !b.m_Deferred.empty())
        {
            Traits::JoinDeferred(a.m_Deferred, b.m_Deferred);
        }
        if (!Traits::Masked())
        {
            a.m_Storage.Merge(b.m_Storage,
                              [](int id, LocalEntry& mine, const LocalEntry& theirs)
                              {
                                  Traits::JoinLocal(id, mine, theirs);
                              });
        }
        else
        {
            a.m_Storage.Merge(b.m_Storage,
                              [&](int id, LocalEntry& mine, const LocalEntry& theirs)
                              {
                                  if (Traits::HasRefs(mine) && !a.m_Borrowers.Contains(id))
                                  {
                                      Traits::DropRefs(mine);
                                  }
                                  if (Traits::HasRefs(theirs) && !b.m_Borrowers.Contains(id))
                                  {
                                      LocalEntry unindexed = theirs;
                                      Traits::DropRefs(unindexed);
                                      Traits::JoinLocal(id, mine, unindexed);
                                      return;
                                  }
                                  Traits::JoinLocal(id, mine, theirs);
                              });
        }
        a.m_Borrowers.Merge(b.m_Borrowers);
        a.m_Pending.Merge(b.m_Pending);
        Traits::Charge(b.m_Touched.size());
        a.m_Touched.insert(a.m_Touched.end(), b.m_Touched.begin(), b.m_Touched.end());
        for (const auto& held : b.m_Held)
        {
            if (std::find(a.m_Held.begin(), a.m_Held.end(), held) == a.m_Held.end())
            {
                a.m_Held.push_back(held);
            }
        }
        return a;
    }

private:
    static auto CopyUnits(const Dense& state) -> uint64_t
    {
        uint64_t total = 1 + state.m_Held.size();
        for (const auto& action : state.m_Deferred)
        {
            total += Traits::Facts(action);
        }
        return total;
    }

    Locals m_Storage;
    // Ids of the locals that may hold references (a superset: references only
    // come from store, a field assignment and unite): the only locals prune() can
    // change, so it visits these instead of every local after each expression
    // (O(nodes x locals) otherwise). prune drops an id once it cleared the local,
    // close drops the ids it erases, unite unions the sets. The visits that cost
    // per-holder work are on the work meter: prune charges one unit per holder, a
    // join the set it takes in, a close that erases a holder the set (a copy is
    // one vector copy and stays at 1 + held + deferred; the copy of locals no
    // longer costs, D105). Holder index (sp2): interned, so a copy is O(1) and a
    // join a memoized union (metered).
    Ids m_Borrowers;
    // Pending index (sp2): a superset of the locals whose pending_results may be
    // non-empty (store, reinstate, a field write and unite add; close drops), so
    // exit checks visit these, not every local.
    Ids m_Pending;
    std::vector<HeldEntry> m_Held;
    std::vector<DeferredEntry> m_Deferred;
    // The locals read (place_paths) or given references (store, field write)
    // since the last prune, as a holder can die at its last read or hold
    // references it is never live with. A prune checks and clears them;
    // operator== ignores it.
    std::vector<int> m_Touched;
    HeldResultsState m_HeldResults;
    bool m_Reachable = true;
};

} // namespace Agni::BorrowView
