#pragma once

// Loop forest, dominators, versions and sparse liveness over the a3 CFG
// (history.md#borrow-sparse sp3, D173 / D175 / D155). One linear point order:
// blocks laid out so every natural loop is contiguous, each block = one entry
// point + one point per instruction ("live at point p" = live after instruction
// p, what the a3 worklist recorded on the AST until sp3). Liveness per symbol
// is a list of point intervals; each edge where a symbol dies gets a death
// entry at the first record point of the edge's target, so a prune there visits
// the dying symbols only, not every live holder.

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "borrow/Cfg.hpp"

namespace Agni::BorrowSsa
{

using Charge = void (*)(uint64_t);
constexpr uint32_t k_None = UINT32_MAX;

struct Work
{
    uint64_t m_Blocks = 0, m_Instructions = 0, m_Loops = 0, m_Points = 0, m_Visits = 0, m_Transfers = 0,
             m_Intervals = 0, m_Deaths = 0, m_Versions = 0, m_Phis = 0, m_Uses = 0, m_Units = 0;
    uint64_t m_ExitRows = 0,
             m_ExitPoints = 0; // D187: loop-exit rows, distinct canonical points
};

class Liveness
{
public:
    // Iterative throughout (no recursion over nesting); every table is O(graph)
    // and charged. Throws std::logic_error (E9000) on an irreducible loop, which
    // the builder cannot make.
    Liveness(const BorrowCfg::Graph& graph, Charge meter);

    [[nodiscard]]
    auto Live(int symbol, uint32_t point) const -> bool;
    // Record points (none when the node records nothing).
    auto After(const Expr* e) const -> uint32_t
    {
        return Lookup(m_ExprPoints, e);
    }
    auto Before(const Stmt* st) const -> uint32_t
    {
        return Lookup(m_BeforePoints, st);
    }
    auto After(const Stmt* st) const -> uint32_t
    {
        return Lookup(m_AfterPoints, st);
    }
    auto Arm(const MatchArm* arm) const -> uint32_t
    {
        return Lookup(m_ArmPoints, arm);
    }
    // A member (D186): `symbol` can root a loan path. O(log |A|).
    [[nodiscard]]
    auto Addressed(int symbol) const -> bool;
    // Death candidates at `point`, the first record point of a branch target
    // (D155), in two parts. Edge deaths: f(symbol) for every symbol live at the
    // end of a branching block and dead at `point`. Loop exits: f(h, c) for each
    // loop h the target's entry edge leaves while symbols are live through all of
    // h (full_plain(h) + full_addressed(h)); some of those are still live at
    // `point`, so a prune checks live() (each candidate = one unit). c = the
    // target's canonical exit point (D187): every full(h) symbol is live at c iff
    // it is live at `point`, and the break blocks of one loop that funnel into
    // its exit share one c.
    template <class F>
    void ForEachEdgeDeath(uint32_t point, F&& f) const
    {
        const uint32_t k_B = RecordBlock(point); // O(log blocks)
        if (k_B == k_None)
        {
            return;
        }
        for (uint32_t i = m_DeathStart[k_B]; i < m_DeathStart[k_B + 1]; ++i)
        {
            f(m_DeathSymbols[i]);
        }
    }
    template <class F>
    void ForEachExit(uint32_t point, F&& f) const
    {
        const uint32_t k_B = RecordBlock(point); // O(log blocks)
        if (k_B == k_None)
        {
            return;
        }
        for (uint32_t i = m_ExitStart[k_B]; i < m_ExitStart[k_B + 1]; ++i)
        {
            f(m_ExitRows[i].m_Loop, m_ExitRows[i].m_Point);
        }
    }
    // Symbols live through all of loop h, split by A (D186): not addressed /
    // addressed.
    struct Span
    {
        const int* m_First = nullptr;
        const int* m_Last = nullptr;
        [[nodiscard]]
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range customization point.
        auto begin() const -> const int*
        {
            return m_First;
        }
        [[nodiscard]]
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range customization point.
        auto end() const -> const int*
        {
            return m_Last;
        }
    };
    [[nodiscard]]
    auto FullPlain(uint32_t h) const -> Span
    {
        return {m_PlainSymbols.data() + m_PlainStart[h], m_PlainSymbols.data() + m_PlainStart[h + 1]};
    }
    [[nodiscard]]
    auto FullAddressed(uint32_t h) const -> Span
    {
        return {m_AddressedSymbols.data() + m_AddressedStart[h], m_AddressedSymbols.data() + m_AddressedStart[h + 1]};
    }
    // Test hook only (AGNI_INTERNAL_CLOSE_CHECK, O(edges x symbols)): every edge
    // death is a candidate at its record point, explicit candidates are dead
    // there, and the SSA invariants hold (each use's version dominates it, phi
    // operands dominate their edges, phis only where the symbol is live); throws
    // std::logic_error.
    void Check() const;

    Work m_Work;

private:
    struct Interval
    {
        uint32_t m_First, m_Last; // inclusive
    };
    struct Version
    {
        uint32_t m_Symbol; // dense index
        uint32_t m_Block;  // def block (phi: the join)
        uint32_t m_Point;  // def point (phi: the block's entry point)
        bool m_Phi = false;
        std::vector<uint32_t> m_Operands; // phi: per predecessor, version or none
    };
    struct Use
    {
        uint32_t m_Symbol, m_Block, m_Point, m_Version;
    };
    template <class Map, class Key>
    static auto Lookup(const Map& map, Key key) -> uint32_t
    {
        const auto k_Found = map.find(key);
        return k_Found == map.end() ? k_None : k_Found->second;
    }
    [[nodiscard]]
    auto SymbolIndex(int symbol) const -> uint32_t;
    [[nodiscard]]
    auto LiveIndex(uint32_t index, uint32_t point) const -> bool;
    [[nodiscard]]
    auto Dominates(uint32_t a, uint32_t b) const -> bool;
    [[nodiscard]]
    auto RecordBlock(uint32_t point) const -> uint32_t; // the block whose first record point it is

    const BorrowCfg::Graph& m_Graph;
    std::unordered_map<int, uint32_t> m_Symbols; // symbol -> dense index
    std::vector<int> m_SymbolIds;                // dense index -> symbol
    std::vector<uint32_t> m_IntervalStart;       // per index, into intervals (+1 sentinel)
    std::vector<Interval> m_Intervals;
    // Death rows per block (+1 sentinel), applied at the block's first record
    // point.
    std::vector<uint32_t> m_DeathStart; // into death_symbols
    std::vector<int> m_DeathSymbols;
    struct ExitRow
    {
        uint32_t m_Loop;  // loop head exiting into the block
        uint32_t m_Point; // the block's canonical exit point (D187)
    };
    std::vector<uint32_t> m_ExitStart; // into exit_rows
    std::vector<ExitRow> m_ExitRows;
    // Per block (loop heads used): symbols live through the whole loop, not in A
    // / in A.
    std::vector<uint32_t> m_PlainStart, m_AddressedStart;
    std::vector<int> m_PlainSymbols, m_AddressedSymbols;
    std::vector<uint32_t> m_FirstRecord; // per block: its first record point (none: no record)
    std::vector<uint32_t> m_Idom, m_DomIn,
        m_DomOut;                    // dominator tree (none: unreachable)
    std::vector<Version> m_Versions; // index 0 = on entry / undefined
    std::vector<Use> m_Uses;
    std::vector<uint32_t> m_BlockEntry; // per block: its entry point
    std::vector<uint32_t> m_Layout;     // blocks in point order
    std::unordered_map<const Expr*, uint32_t> m_ExprPoints;
    std::unordered_map<const Stmt*, uint32_t> m_BeforePoints, m_AfterPoints;
    std::unordered_map<const MatchArm*, uint32_t> m_ArmPoints;
};

} // namespace Agni::BorrowSsa
