#pragma once

// Sparse engine support (history.md#borrow-sparse sp5-sp6). The sp5 shadow
// (per-step compare beside the dense pass, D173) died at sp6j: the sparse
// engine decides, the dense pass is the test-only oracle (D176). Left here: the
// per-transfer write log the static-defs hook reads (sp6h) and the loan region
// table (`Regions`, sp6e1) the engine's RefSet holds.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Undo.hpp"

namespace Agni::BorrowSparse
{

// The writes Dense's mutators made during the current block's transfer (null:
// no static-defs hook): (symbol, -1) = a def, (symbol, -3) = a death.
using WriteLog = std::vector<std::pair<int, int>>;
inline auto Writes() -> WriteLog*&
{
    thread_local WriteLog* log = nullptr;
    return log;
}
inline void Wrote(int id)
{
    if (auto* log = Writes())
    {
        log->emplace_back(id, -1);
    }
}
// (symbol, -3): the symbol is dead here (its references dropped); no check
// reads it before a new def, so its version stays as it was (n breaks dropping
// n references: no n^2 defs).
inline void Died(int id)
{
    if (auto* log = Writes())
    {
        log->emplace_back(id, -3);
    }
}

// Ops: Local, Refs (the reference set), refs(const Local&) -> Refs,
// clear_refs(Local&), join(Local&, const Local&) (the dense local join),
// unite(Refs&, const Refs&). State = borrow_view::Dense<Traits>. sp6e1
// (history.md#borrow-sparse sp6 §1): a body's loan regions, out of the shadow
// so the engine's RefSet can hold one (slice e2). A region is a base (an
// explicit set, hash-consed by `Ops::key`, so equal sets are one region), a
// pair union (memo per unordered pair) or a keyed phi (one mutable region per
// key: (join block | share owner, slot)). null = no loans. Regions only grow
// and live until the body's checker drops the table (deque: stable addresses).
// sp6e2: every node and sub edge is charged to the body's meter when made
// (`footprint` = their count <= units charged, the forward-work `tables` term),
// materialize 1 unit per region visited.
template <class Refs, class Ops>
class Regions
{
public:
    using Charge = void (*)(uint64_t);
    explicit Regions(Charge charge = nullptr) : m_Charge(charge)
    {
    }
    struct Region
    {
        std::optional<Refs> m_Base;
        std::vector<const Region*> m_Subs;
        // D407: the loans of a phi-free region (a base, or a union of phi-free
        // regions), which never change once made; materialize stops here. Null
        // under a phi (mutable).
        std::optional<Refs> m_Fixed;
        // D411: the regions with this one among their subs (stale ones after a
        // replace are harmless: they only over-invalidate). Not kept on fixed
        // regions (never change).
        mutable std::vector<const Region*> m_Supers;
        // D411: no memo entry above has been made through this region since its
        // last invalidation (a walk clears it), so a further change stops here.
        mutable bool m_Unseen = true;
        // sp6f (D414): bumped with each invalidation that marks this region, so a
        // caller's memo keyed by handle (the H side's permit unions) is valid while
        // it is unchanged.
        mutable uint64_t m_Generation = 0;
        // D411: n-ary join of a non-head phi: the block join (run) that last set
        // its operands and the operands gathered so far in that run (committed by
        // end_join).
        uint64_t m_Run = 0;
        std::vector<const Region*> m_PendingRegions;
        // sp6g (C side): every region that ever had this one among its subs, fixed
        // or not (a replaced phi's old edges stay: the reverse walk
        // over-approximates, its caller filters exactly). One entry per (super,
        // sub) edge made, so <= the charged edges.
        mutable std::vector<const Region*> m_Ups;
        // sp6g2b (C side): the holders ever given this region (`note_holder`: a
        // local symbol
        // >= 0, kDeferred, kHeld), one entry per (region, holder) pair;
        // over-approximates (a holder that moved on stays listed, the query checks
        // its current handle).
        mutable std::vector<int> m_Holders;
    };
    using Handle = const Region*;
    static constexpr int k_Deferred = -1; // a deferred call's argument (`note_holder` key)
    static constexpr int k_Held = -2;     // a held value of the statement being checked
    using Key = std::pair<uint32_t, int>;

    // The base region of `refs` (null when empty): one per distinct set.
    auto Base(const Refs& refs) -> Handle
    {
        if (refs == Refs())
        {
            return nullptr;
        }
        auto [found, fresh] = m_Bases.try_emplace(Ops::Key(refs), nullptr);
        if (fresh)
        {
            Spend(1, 0);
            m_Regions.push_back({refs, {}, refs, {}, true, 0, 0, {}, {}, {}});
            found->second = &m_Regions.back();
            m_MadeBases.push_back(found->second);
        }
        return found->second;
    }
    // sp6g: the base regions in creation order (the C side indexes them by loan
    // as they come).
    [[nodiscard]]
    auto MadeBases() const noexcept -> const std::vector<Handle>&
    {
        return m_MadeBases;
    }
    // a + b: null and a == b are identities; else one union region per unordered
    // pair.
    auto Unite(Handle a, Handle b) -> Handle
    {
        if (!a || a == b)
        {
            return b;
        }
        if (!b)
        {
            return a;
        }
        if (std::less<Handle>{}(b, a))
        {
            std::swap(a, b);
        }
        auto [found, fresh] = m_Unions.try_emplace(std::make_pair(a, b), nullptr);
        if (fresh)
        {
            std::optional<Refs> fixed;
            if (a->m_Fixed && b->m_Fixed)
            {
                fixed = *a->m_Fixed;
                Ops::Unite(*fixed, *b->m_Fixed);
                // D407: a phi-free side that already holds the other's loans is the
                // union (the memo maps the pair to it): loop-head joins of unchanged
                // sets make no region.
                if (*fixed == *a->m_Fixed || *fixed == *b->m_Fixed)
                {
                    if (m_Charge)
                    {
                        m_Charge(1);
                    }
                    ++m_Aliases;
                    found->second = *fixed == *a->m_Fixed ? a : b;
                    return found->second;
                }
            }
            Spend(1, 2);
            m_Regions.push_back({std::nullopt, {a, b}, std::move(fixed), {}, true, 0, 0, {}, {}, {}});
            found->second = &m_Regions.back();
            Link(&m_Regions.back(), a);
            Link(&m_Regions.back(), b);
        }
        return found->second;
    }
    // D411: one block's entry join (forward, sparse): between begin_join and
    // end_join a non-head phi gathers every predecessor pair's operands and takes
    // them once at end_join (one replace per block run instead of a replace +
    // grow per pairwise unite).
    void BeginJoin()
    {
        ++m_Run;
    }
    void EndJoin()
    {
        for (Region* own : m_Touched)
        {
            if (own->m_Subs != own->m_PendingRegions)
            {
                Spend(0, own->m_PendingRegions.size());
                m_Edges -= own->m_Subs.size();
                for (Handle sub : own->m_PendingRegions)
                {
                    if (std::find(own->m_Subs.begin(), own->m_Subs.end(), sub) == own->m_Subs.end())
                    {
                        Link(own, sub);
                    }
                }
                own->m_Subs = own->m_PendingRegions;
                Changed(own);
            }
            own->m_PendingRegions.clear();
        }
        m_Touched.clear();
    }
    // A join cut short by a throw (budget, stop): its gathered operands are
    // dropped.
    void AbandonJoin() noexcept
    {
        for (Region* own : m_Touched)
        {
            own->m_PendingRegions.clear();
        }
        m_Touched.clear();
    }
    // The phi of `key` over `operands` (distinct, non-null, in order). One
    // operand and no phi yet -> that operand (no region). The key's phi already
    // made: a loop head (`keep`) or a phi among its own operands (it flowed back
    // around a loop: own = own + the rest) grows its subs; any other block's phi
    // takes this run's operands (dense is monotone, so they cover every earlier
    // run's, and the regions are read only at the fixpoint). sp6i (D422): the
    // anticipated phi of an owner head's first run: `key`'s phi over `operand`
    // alone (a region even with one operand, so the handle never changes as the
    // loop's back edges add subs). Already made -> grows (loop-head keep).
    auto Anticipate(Key key, Handle operand) -> Handle
    {
        if (m_Phis.contains(key))
        {
            return Phi(key, {operand}, true);
        }
        Spend(1, 1);
        m_Regions.push_back({std::nullopt, {operand}, std::nullopt, {}, true, 0, 0, {}, {}, {}});
        Region* own = &m_Regions.back();
        Link(own, operand);
        m_Phis.emplace(key, own);
        return own;
    }
    // The phi made for `key` so far (null: none yet). sp6i: a shared head's guard
    // reads it.
    auto FindPhi(Key key) const -> Handle
    {
        const auto k_Node = m_Phis.find(key);
        return k_Node == m_Phis.end() ? nullptr : k_Node->second;
    }
    auto Phi(Key key, std::vector<Handle> operands, bool keep) -> Handle
    {
        const auto k_Node = m_Phis.find(key);
        if (k_Node != m_Phis.end())
        {
            Region* own = k_Node->second;
            const bool k_Self = std::erase(operands, own) > 0;
            if (!keep && m_Run != 0 && own->m_Run == m_Run)
            {
                // D411: a later predecessor pair of this block run: gather, end_join
                // takes them
                for (Handle sub : operands)
                {
                    if (std::find(own->m_PendingRegions.begin(), own->m_PendingRegions.end(), sub) ==
                        own->m_PendingRegions.end())
                    {
                        own->m_PendingRegions.push_back(sub);
                    }
                }
                return own;
            }
            if (keep || k_Self)
            {
                bool grew = false;
                for (Handle sub : operands)
                {
                    if (std::find(own->m_Subs.begin(), own->m_Subs.end(), sub) == own->m_Subs.end())
                    {
                        Spend(0, 1);
                        own->m_Subs.push_back(sub);
                        Link(own, sub);
                        grew = true;
                    }
                }
                if (grew)
                {
                    Changed(own);
                }
                return own;
            }
            if (operands.size() > 1)
            {
                if (m_Run != 0)
                { // D411: this run's first pair; end_join compares and
                  // takes them
                    own->m_Run = m_Run;
                    own->m_PendingRegions = std::move(operands);
                    m_Touched.push_back(own);
                    return own;
                }
                if (own->m_Subs == operands)
                { // this run's operands = the last run's
                    return own;
                }
                Spend(0, operands.size());
                m_Edges -= own->m_Subs.size();
                for (Handle sub : operands)
                {
                    Link(own, sub);
                }
                own->m_Subs = std::move(operands);
                Changed(own);
                return own;
            }
            return operands.empty() ? nullptr : operands[0];
        }
        if (operands.size() > 1)
        {
            Spend(1, operands.size());
            m_Regions.push_back({std::nullopt, operands, std::nullopt, {}, true, 0, 0, {}, {}, {}});
            Region* own = &m_Regions.back();
            for (Handle sub : operands)
            {
                Link(own, sub);
            }
            if (!keep && m_Run != 0)
            {
                own->m_Run = m_Run;
                own->m_PendingRegions = std::move(operands);
                m_Touched.push_back(own);
            }
            m_Phis.emplace(key, own);
            return own;
        }
        return operands.empty() ? nullptr : operands[0];
    }
    // The loans of `region`: the union of every reachable base (a region DAG with
    // cycles through phis; each region visited once). A phi-free region's loans
    // are kept (D407), so the walk ends there: a union chain built by joins
    // materializes in O(1). A region under a phi is memoized (D408; 1 unit per
    // hit; entries <= regions, in `footprint`). D411: an entry is dropped only
    // when a phi it reaches changes (the change walks the super edges up,
    // stopping at regions no memo entry was made through since).
    auto Materialize(Handle region, bool (*stopped)() = nullptr) const -> Refs
    {
        if (stopped && stopped())
        {
            return Refs{};
        }
        if (!region || region->m_Fixed)
        {
            return Walk(region, true);
        }
        BorrowUndo::NoteFill(m_Memo, region);
        auto [found, fresh] = m_Memo.try_emplace(region);
        if (!fresh && found->second.first)
        {
            return found->second.second; // D411: a valid entry is a fixed set (D407): uncharged
        }
        return Fold<Refs>(
            region,
            [this](Handle at) -> const Refs*
            {
                const auto k_Memo = m_Memo.find(at);
                return k_Memo != m_Memo.end() && k_Memo->second.first ? &k_Memo->second.second : nullptr;
            },
            [this](Handle at, const Refs& loans)
            {
                BorrowUndo::NoteFill(m_Memo, at);
                m_Memo[at] = {true, loans};
            },
            [](const Refs& loans)
            {
                return loans;
            },
            [](Refs& into, const Refs& from)
            {
                Ops::Unite(into, from);
            },
            true, stopped);
    }
    // D411 / D432 (SCC fold): Tarjan over the regions under `region` with no
    // valid memo entry
    // (`hit(handle)` -> the entry or null); every region of a finished strongly
    // connected component (one loop's phis: they hold each other) gets the
    // component's value (`put`), so each region is walked once until a change it
    // reaches. A region's value = `leaf(base)` joined with its subs' values. 1
    // unit per region visited and per memoized (or, with `stop_fixed`, fixed)
    // region it stops at. `stop_fixed` (materialize): a fixed sub contributes
    // `leaf(*fixed)` without a visit; else (summaries: escape, permits) a fixed
    // region is walked like any other (its subs, or its base at a leaf), memoized
    // too (fixed regions never change: their generation stays 0). Every non-fixed
    // region visited is marked seen (`unseen = false`), so a later change below
    // it bumps the generations above: a caller's memo keyed by (handle,
    // generation) stays exact.
    template <class V, class Hit, class Put, class Leaf, class Join>
    auto Fold(Handle region, Hit&& hit, Put&& put, Leaf&& leaf, Join&& join, bool stopFixed = false,
              bool (*stopped)() = nullptr) const -> V
    {
        if (stopped && stopped())
        {
            return V{};
        }
        struct Info
        {
            uint32_t m_Index;
            uint32_t m_Low;
            bool m_Open;
            V m_Value;
        };
        std::unordered_map<Handle, Info> info;
        std::vector<Handle> open;
        std::vector<std::pair<Handle, size_t>> frames;
        uint32_t next = 0;
        const auto k_Enter = [&](Handle at)
        {
            if (m_Charge)
            {
                m_Charge(1);
            }
            if (stopped && stopped())
            {
                return;
            }
            if (!at->m_Fixed)
            {
                BorrowUndo::NoteValue(at->m_Unseen);
                at->m_Unseen = false;
            }
            // NOLINTNEXTLINE(misc-const-correctness) -- Mutated via join(mine.m_Value, ...) in template lambda.
            auto& mine = info.emplace(at, Info{next, next, true, V()}).first->second;
            if (at->m_Base)
            {
                join(mine.m_Value, leaf(*at->m_Base));
            }
            ++next;
            open.push_back(at);
            frames.emplace_back(at, 0);
        };
        k_Enter(region);
        if (stopped && stopped())
        {
            return V{};
        }
        while (!frames.empty())
        {
            if (stopped && stopped())
            {
                return V{};
            }
            auto& [at, subAt] = frames.back();
            Info& mine = info.at(at);
            if (subAt < at->m_Subs.size())
            {
                Handle sub = at->m_Subs[subAt++];
                if (!sub)
                {
                    continue;
                }
                if (stopFixed && sub->m_Fixed)
                {
                    if (m_Charge)
                    {
                        m_Charge(1);
                    }
                    join(mine.m_Value, leaf(*sub->m_Fixed));
                    continue;
                }
                if (const auto k_Seen = info.find(sub); k_Seen != info.end())
                {
                    if (k_Seen->second.m_Open)
                    {
                        mine.m_Low = std::min(mine.m_Low, k_Seen->second.m_Index);
                    }
                    else
                    {
                        join(mine.m_Value, k_Seen->second.m_Value);
                    }
                    continue;
                }
                if (const auto* memo = hit(sub))
                {
                    if (m_Charge)
                    {
                        m_Charge(1);
                    }
                    join(mine.m_Value, *memo);
                    continue;
                }
                k_Enter(sub);
                continue;
            }
            const Handle k_Done = at;
            frames.pop_back();
            if (mine.m_Low == mine.m_Index)
            {
                V value{};
                size_t from = open.size();
                while (open[from - 1] != k_Done)
                {
                    --from;
                }
                --from;
                for (size_t i = from; i < open.size(); ++i)
                {
                    join(value, info.at(open[i]).m_Value);
                }
                for (size_t i = from; i < open.size(); ++i)
                {
                    Info& member = info.at(open[i]);
                    member.m_Open = false;
                    member.m_Value = value;
                    if (stopped && stopped())
                    {
                        return V{};
                    }
                    put(open[i], value);
                }
                open.resize(from);
            }
            if (!frames.empty())
            {
                Info& parent = info.at(frames.back().first);
                const Info& child = info.at(k_Done);
                if (child.m_Open)
                {
                    parent.m_Low = std::min(parent.m_Low, child.m_Low);
                }
                else
                {
                    join(parent.m_Value, child.m_Value);
                }
            }
        }
        if (stopped && stopped())
        {
            return V{};
        }
        return info.at(region).m_Value;
    }
    // materialize off the meter: consistency checks (CROSSCHECK) only.
    auto Peek(Handle region) const -> Refs
    {
        return Walk(region, false);
    }
    // Off the meter (CROSSCHECK invariant): some region under `region` holds a
    // loan; stops at the first one (a full `peek` per RefSet == made SPARSE +
    // CROSSCHECK superlinear, D410).
    auto HoldsLoans(Handle region) const -> bool
    {
        if (m_Holding.contains(region))
        {
            return true;
        }
        std::unordered_set<Handle> seen;
        std::vector<Handle> stack;
        if (region)
        {
            stack.push_back(region);
        }
        while (!stack.empty())
        {
            Handle at = stack.back();
            stack.pop_back();
            if (!seen.insert(at).second)
            {
                continue;
            }
            if (m_Holding.contains(at) ||
                (at->m_Fixed ? !(*at->m_Fixed == Refs()) : at->m_Base && !(*at->m_Base == Refs())))
            {
                m_Holding.insert(region);
                return true;
            }
            for (Handle sub : at->m_Subs)
            {
                stack.push_back(sub);
            }
        }
        return false;
    }
    [[nodiscard]]
    auto Size() const -> size_t
    {
        return m_Regions.size();
    }
    // Regions + sub edges held (each charged once when made): the forward-work
    // `tables` term.
    [[nodiscard]]
    auto Footprint() const -> uint64_t
    {
        return m_Regions.size() + m_Edges + m_Aliases + m_Memo.size() + m_HolderEdges.size();
    }
    // sp6g2b: the region -> holders index (`Region::holders`), filled at each
    // write that gives a holder a region. D416: off the meter, as the holder
    // index (add_borrower / touch) the same writes feed: O(1) per write the meter
    // already charges; the pairs (<= writes) are in `footprint`, so the tables
    // bound still sees them.
    void NoteHolder(Handle region, int key) const
    {
        if (region && m_HolderEdges.insert({region, key}).second)
        {
            region->m_Holders.push_back(key);
        }
    }
    // Off the meter (CROSSCHECK): whether `key` is listed under `region`.
    auto ListsHolder(Handle region, int key) const -> bool
    {
        return m_HolderEdges.contains({region, key});
    }

private:
    auto Walk(Handle region, bool charged) const -> Refs
    {
        if (region && region->m_Fixed)
        { // O(1), like an eager set copy: uncharged
            return *region->m_Fixed;
        }
        Refs result;
        std::unordered_set<Handle> seen;
        std::vector<Handle> stack;
        if (region)
        {
            stack.push_back(region);
        }
        while (!stack.empty())
        {
            Handle at = stack.back();
            stack.pop_back();
            if (!seen.insert(at).second)
            {
                continue;
            }
            if (m_Charge && charged)
            {
                m_Charge(1);
            }
            if (at->m_Fixed)
            {
                Ops::Unite(result, *at->m_Fixed);
                continue;
            }
            // `unseen` untouched: a walk makes no memo entry (peek is off the meter,
            // D411)
            for (Handle sub : at->m_Subs)
            {
                stack.push_back(sub);
            }
        }
        return result;
    }
    // D411: `super` gains `sub` (super edge kept only under a mutable sub). D412:
    // one entry per (super, sub) pair, each paired with a sub edge charged when
    // it was made (`spend`).
    void Link(const Region* super, Handle sub)
    {
        if (sub && m_Linked.emplace(super, sub).second)
        {
            sub->m_Ups.push_back(super);
            if (!sub->m_Fixed)
            {
                sub->m_Supers.push_back(super);
            }
        }
    }
    // D411: `region`'s loans changed: drop the memo entries made through it (1
    // unit per region marked); a region still unseen since its last mark has none
    // above it. D412: the whole walk invalidates before the charge, so a budget
    // throw leaves no valid stale entry.
    void Changed(const Region* region)
    {
        std::vector<const Region*> stack{region};
        uint64_t marked = 0;
        while (!stack.empty())
        {
            const Region* at = stack.back();
            stack.pop_back();
            if (at->m_Unseen)
            {
                continue;
            }
            if (const auto k_Found = m_Memo.find(at); k_Found != m_Memo.end())
            {
                k_Found->second.first = false;
            }
            at->m_Unseen = true;
            ++at->m_Generation;
            ++marked;
            for (const Region* super : at->m_Supers)
            {
                stack.push_back(super);
            }
        }
        if (m_Charge && marked)
        {
            m_Charge(marked);
        }
    }
    // Charged growth: `nodes` new regions + `edges` new sub edges, 1 unit each.
    void Spend(uint64_t nodes, uint64_t edges)
    {
        if (m_Charge)
        {
            m_Charge(nodes + edges);
        }
        m_Edges += edges;
    }
    // boost::hash_combine mix (the 64-bit golden-ratio constant), so pointer
    // pairs spread.
    static auto Combine(size_t seed, size_t value) -> size_t
    {
        return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6u) + (seed >> 2u));
    }
    struct PairHash
    {
        auto operator()(const std::pair<Handle, Handle>& key) const -> size_t
        {
            return Combine(std::hash<Handle>{}(key.first), std::hash<Handle>{}(key.second));
        }
        auto operator()(const Key& key) const -> size_t
        {
            return Combine(std::hash<uint32_t>{}(key.first), std::hash<int>{}(key.second));
        }
    };
    Charge m_Charge;
    uint64_t m_Edges = 0;
    uint64_t m_Aliases = 0;         // union memo entries naming one side (D407)
    uint64_t m_Run = 0;             // D411: block joins begun (0 = none: replace at once)
    std::vector<Region*> m_Touched; // D411: phis gathering this run's operands
    mutable std::unordered_map<Handle, std::pair<bool, Refs>> m_Memo; // valid, loans (D408 / D411)
    mutable std::unordered_set<Handle> m_Holding;                     // holds_loans() == true (regions only grow)
    std::deque<Region> m_Regions;
    std::unordered_map<uint64_t, Handle> m_Bases;
    std::unordered_map<std::pair<Handle, Handle>, Handle, PairHash> m_Unions;
    std::unordered_map<Key, Region*, PairHash> m_Phis;
    std::unordered_set<std::pair<Handle, Handle>, PairHash> m_Linked; // D412: (super, sub) kept
    std::vector<Handle> m_MadeBases;                                  // sp6g: base regions in creation order
    struct HolderHash
    {
        auto operator()(const std::pair<Handle, int>& key) const -> size_t
        {
            return Combine(std::hash<Handle>{}(key.first), std::hash<int>{}(key.second));
        }
    };
    mutable std::unordered_set<std::pair<Handle, int>, HolderHash> m_HolderEdges; // sp6g2b
};

} // namespace Agni::BorrowSparse
