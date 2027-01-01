#include "borrow/Ssa.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Work.hpp"

namespace Agni::BorrowSsa
{
namespace
{
using BorrowCfg::Instruction;
constexpr uint32_t k_ExitBlock = 1;

auto Checked(size_t value) -> uint32_t
{
    if (value >= k_None)
    {
        Agni::BorrowInternal::FatalBorrowError("internal error: borrow liveness tables exceed 32-bit ids");
    }
    return static_cast<uint32_t>(value);
}
auto Records(const Instruction& instruction) -> bool
{
    return instruction.m_Kind != Instruction::Kind::Kill;
}
} // namespace

Liveness::Liveness(const BorrowCfg::Graph& graph, Charge meter) : m_Graph(graph)
{
    auto charge = [&](uint64_t units)
    {
        m_Work.m_Units += units;
        meter(units);
    };
    const auto& blocks = graph.m_Blocks;
    const uint32_t k_Count = Checked(blocks.size());
    m_Work.m_Blocks = k_Count;

    // Loop forest (Havlak-style, union-find): heads innermost first (an inner
    // head is built after its outer one, so a larger index), each natural loop
    // found by a backward search from its latches that steps over
    // already-collapsed inner loops. The builder's first edge into a head is the
    // entry edge (borrow/cfg.cc: `edge(current, head)` right after `block()`).
    std::vector<uint32_t> innermost(k_Count, k_None);
    std::vector<uint32_t> parent(k_Count, k_None);
    std::vector<uint32_t> rep(k_Count);
    std::vector<bool> head(k_Count, false);
    for (uint32_t b = 0; b < k_Count; ++b)
    {
        rep[b] = b;
    }
    const auto k_Find = [&](uint32_t b)
    {
        uint32_t root = b;
        while (rep[root] != root)
        {
            root = rep[root];
        }
        while (rep[b] != root)
        {
            b = std::exchange(rep[b], root);
        }
        return root;
    };
    std::vector<uint32_t> stamp(k_Count, k_None);
    std::vector<uint32_t> stack;
    for (uint32_t h = k_Count; h-- > 0;)
    {
        if (Agni::BorrowInternal::BorrowAborted())
        {
            return;
        }
        const auto k_Preds = graph.BlockPredecessors(h);
        if (!blocks[h].m_LoopHead || k_Preds.empty())
        {
            continue;
        }
        head[h] = true;
        innermost[h] = h;
        ++m_Work.m_Loops;
        stamp[h] = h;
        for (size_t i = 1; i < k_Preds.size(); ++i)
        {
            const uint32_t k_X = k_Find(k_Preds[i]);
            if (stamp[k_X] != h)
            {
                stamp[k_X] = h;
                stack.push_back(k_X);
            }
        }
        while (!stack.empty())
        {
            if (Agni::BorrowInternal::BorrowAborted())
            {
                return;
            }
            const uint32_t k_X = stack.back();
            stack.pop_back();
            if (head[k_X])
            {
                parent[k_X] = h;
            }
            else
            {
                innermost[k_X] = h;
            }
            rep[k_X] = h;
            const auto k_XPreds = graph.BlockPredecessors(k_X);
            charge(1 + k_XPreds.size());
            for (const uint32_t k_P : k_XPreds)
            {
                const uint32_t k_Y = k_Find(k_P);
                if (stamp[k_Y] != h)
                {
                    stamp[k_Y] = h;
                    stack.push_back(k_Y);
                }
            }
        }
        if (k_Find(k_Preds[0]) == h)
        {
            Agni::BorrowInternal::FatalBorrowError("internal error: irreducible loop in the borrow CFG");
        }
    }

    // Layout: a walk of the forest, each loop's blocks and inner loops in block
    // order, so every loop is one contiguous block range and one contiguous point
    // range.
    const uint32_t k_Root = k_Count;
    std::vector<std::vector<uint32_t>> children(k_Count + 1); // entry: block b = b, loop h = count + 1 + h
    for (uint32_t b = 0; b < k_Count; ++b)
    {
        if (head[b])
        {
            children[parent[b] == k_None ? k_Root : parent[b]].push_back(k_Count + 1 + b);
            children[b].push_back(b);
        }
        else
        {
            children[innermost[b] == k_None ? k_Root : innermost[b]].push_back(b);
        }
    }
    std::vector<uint32_t> position(k_Count, k_None);
    auto& order = m_Layout;
    order.reserve(k_Count);
    std::vector<uint32_t> loopLow(k_Count, k_None);
    std::vector<uint32_t> loopHigh(k_Count, 0); // block positions
    std::vector<std::pair<uint32_t, size_t>> walk{{k_Root, 0}};
    while (!walk.empty())
    {
        auto& [node, next] = walk.back();
        if (next == children[node].size())
        {
            if (node != k_Root && !order.empty() && loopLow[node] != k_None)
            {
                loopHigh[node] = Checked(order.size() - 1);
            }
            walk.pop_back();
            continue;
        }
        const uint32_t k_Item = children[node][next++];
        if (k_Item > k_Count)
        {
            const uint32_t k_H = k_Item - k_Count - 1;
            loopLow[k_H] = Checked(order.size());
            walk.emplace_back(k_H, 0);
        }
        else
        {
            position[k_Item] = Checked(order.size());
            order.push_back(k_Item);
        }
    }
    charge(k_Count);
    m_BlockEntry.assign(k_Count, k_None);
    m_FirstRecord.assign(k_Count, k_None);
    uint32_t points = 0;
    for (const uint32_t k_B : order)
    {
        m_BlockEntry[k_B] = points;
        points = Checked(points + 1 + blocks[k_B].m_InstrCount);
        m_Work.m_Instructions += blocks[k_B].m_InstrCount;
    }
    m_Work.m_Points = points;
    charge(points);
    auto inLoop = [&](uint32_t h, uint32_t b)
    {
        return position[b] >= loopLow[h] && position[b] <= loopHigh[h];
    };
    auto pointLow = [&](uint32_t h)
    {
        return m_BlockEntry[order[loopLow[h]]];
    };
    auto pointHigh = [&](uint32_t h)
    {
        const uint32_t k_Last = order[loopHigh[h]];
        return Checked(m_BlockEntry[k_Last] + blocks[k_Last].m_InstrCount);
    };

    // Symbols, defs and uses in point order (uses: reads; defs: Kill, arm
    // bindings). Record sites: the last write per AST node in block-index order,
    // as the old record pass did.
    std::vector<std::vector<uint32_t>> defs;
    struct UseSite
    {
        uint32_t m_Block, m_Index;
    };
    std::vector<std::vector<UseSite>> useSites;
    for (const uint32_t k_B : order)
    {
        const auto k_Instructions = graph.BlockInstructions(k_B);
        for (uint32_t i = 0; i < k_Instructions.size(); ++i)
        {
            const auto& instruction = k_Instructions[i];
            if (instruction.m_Kind == Instruction::Kind::Evaluate && instruction.m_Symbol >= 0)
            {
                auto [found, fresh] = m_Symbols.try_emplace(instruction.m_Symbol, Checked(m_SymbolIds.size()));
                if (fresh)
                {
                    m_SymbolIds.push_back(instruction.m_Symbol);
                    defs.emplace_back();
                    useSites.emplace_back();
                }
                useSites[found->second].push_back({k_B, i});
            }
        }
    }
    for (const uint32_t k_B : order)
    {
        const auto k_Instructions = graph.BlockInstructions(k_B);
        bool firstAstRecord = false;
        for (uint32_t i = 0; i < k_Instructions.size(); ++i)
        {
            const auto& instruction = k_Instructions[i];
            const uint32_t k_Point = m_BlockEntry[k_B] + 1 + i;
            const auto k_Define = [&](int symbol)
            {
                if (const auto k_Found = m_Symbols.find(symbol); k_Found != m_Symbols.end())
                {
                    defs[k_Found->second].push_back(k_Point);
                }
            };
            if (instruction.m_Kind == Instruction::Kind::Kill)
            {
                k_Define(instruction.m_Symbol);
            }
            else if (instruction.m_Kind == Instruction::Kind::Arm)
            {
                for (const int k_Symbol : instruction.m_Arm->m_Symbols)
                {
                    k_Define(k_Symbol);
                }
            }
            if (Records(instruction))
            {
                const bool k_HasAstPoint =
                    instruction.m_Kind != Instruction::Kind::Evaluate || instruction.m_Expr != nullptr;
                if (k_HasAstPoint && !firstAstRecord)
                {
                    m_FirstRecord[k_B] = k_Point;
                    firstAstRecord = true;
                }
                else if (m_FirstRecord[k_B] == k_None)
                {
                    m_FirstRecord[k_B] = k_Point;
                }
            }
        }
    }
    for (uint32_t b = 0; b < k_Count; ++b)
    { // the old pass ran each block backwards
        const auto k_Instructions = graph.BlockInstructions(b);
        for (uint32_t i = Checked(k_Instructions.size()); i-- > 0;)
        {
            const auto& instruction = k_Instructions[i];
            const uint32_t k_Point = m_BlockEntry[b] + 1 + i;
            switch (instruction.m_Kind)
            {
            case Instruction::Kind::Evaluate:
                if (instruction.m_Expr)
                { // null: a K20 drop use (D763), no record point
                    m_ExprPoints[instruction.m_Expr] = k_Point;
                }
                break;
            case Instruction::Kind::Before:
                m_BeforePoints[instruction.m_Stmt] = k_Point;
                break;
            case Instruction::Kind::After:
                m_AfterPoints[instruction.m_Stmt] = k_Point;
                break;
            case Instruction::Kind::Arm:
                m_ArmPoints[instruction.m_Arm] = k_Point;
                break;
            case Instruction::Kind::Kill:
                break;
            }
        }
    }
    charge(m_Work.m_Instructions);

    // Edges that leave a loop from a branching block: where a symbol live through
    // the whole loop can die. Each edge is listed under the loops it leaves (a
    // break leaves one).
    std::vector<std::vector<uint32_t>> exits(k_Count);
    for (uint32_t p = 0; p < k_Count; ++p)
    {
        if (Agni::BorrowInternal::BorrowAborted())
        {
            return;
        }
        const auto k_Successors = graph.BlockSuccessors(p);
        if (k_Successors.size() < 2)
        {
            continue;
        }
        for (const uint32_t k_S : k_Successors)
        {
            if (k_S == k_ExitBlock)
            {
                continue;
            }
            for (uint32_t h = innermost[p]; h != k_None && !inLoop(h, k_S); h = parent[h])
            {
                if (Agni::BorrowInternal::BorrowAborted())
                {
                    return;
                }
                exits[h].push_back(k_S);
                charge(1);
            }
        }
    }

    // Liveness per symbol: backward search from its uses to its defs over blocks.
    // A loop head reached live whose loop holds no def of the symbol makes the
    // whole loop live (every block of a natural loop reaches the head def-free):
    // one interval, inner blocks never visited.
    const uint32_t k_SymbolCount = Checked(m_SymbolIds.size());
    m_IntervalStart.assign(k_SymbolCount + 1, 0);
    std::vector<Interval> covers;
    std::map<uint32_t, uint32_t> full; // block-position ranges of wholly live loops
    std::vector<uint32_t> visited(k_Count, k_None);
    std::vector<uint32_t> candidates;
    std::vector<uint32_t> worklist;
    // Deaths: (point, symbol) from the edges a symbol's search crossed, plus
    // (loop, symbol) for each loop a symbol is live through: its exits name the
    // loop, not each symbol (a loop with k exits and m such symbols costs k + m
    // entries, not k x m; a prune filters them by live).
    std::vector<std::pair<uint32_t, int>> deathPairs;
    std::vector<std::pair<uint32_t, int>> fullPairs;
    std::vector<uint32_t> deathStamp(k_Count, k_None);
    std::vector<uint32_t> fullStamp(k_Count, k_None);
    for (uint32_t index = 0; index < k_SymbolCount; ++index)
    {
        const auto& defPoints = defs[index];
        covers.clear();
        full.clear();
        candidates.clear();
        auto defBetween = [&](uint32_t low,
                              uint32_t high)
        { // latest def point in [low, high]
            const auto k_At = std::upper_bound(defPoints.begin(), defPoints.end(), high);
            if (k_At == defPoints.begin() || *(k_At - 1) < low)
            {
                return k_None;
            }
            return *(k_At - 1);
        };
        const auto k_InFull = [&](uint32_t b)
        {
            const auto k_At = full.upper_bound(position[b]);
            return k_At != full.begin() && std::prev(k_At)->second >= position[b];
        };
        // The symbol is live at point entry(b) + j (before instruction j of b).
        const auto k_WalkBack = [&](uint32_t b, uint32_t j)
        {
            ++m_Work.m_Transfers;
            const uint32_t k_Entry = m_BlockEntry[b];
            const uint32_t k_Def = j == 0 ? k_None : defBetween(k_Entry + 1, k_Entry + j);
            if (k_Def != k_None)
            {
                covers.push_back({k_Def, k_Entry + j});
                return;
            }
            covers.push_back({k_Entry, k_Entry + j});
            const auto k_Preds = graph.BlockPredecessors(b);
            if (head[b] && defBetween(pointLow(b), pointHigh(b)) == k_None)
            {
                covers.push_back({pointLow(b), pointHigh(b)});
                const uint32_t k_Low = loopLow[b];
                const uint32_t k_High = loopHigh[b];
                full.erase(full.lower_bound(k_Low), full.upper_bound(k_High));
                full.emplace(k_Low, k_High);
                if (fullStamp[b] != index)
                {
                    fullStamp[b] = index;
                    fullPairs.emplace_back(b, m_SymbolIds[index]);
                }
                for (const uint32_t k_P : k_Preds)
                {
                    if (!inLoop(b, k_P))
                    {
                        worklist.push_back(k_P);
                    }
                }
                charge(1 + k_Preds.size());
                return;
            }
            worklist.insert(worklist.end(), k_Preds.begin(), k_Preds.end());
            charge(1 + k_Preds.size());
        };
        for (const auto& site : useSites[index])
        {
            if (Agni::BorrowInternal::BorrowAborted())
            {
                return;
            }
            k_WalkBack(site.m_Block, site.m_Index);
        }
        while (!worklist.empty())
        {
            if (Agni::BorrowInternal::BorrowAborted())
            {
                return;
            }
            const uint32_t k_B = worklist.back();
            worklist.pop_back();
            if (visited[k_B] == index || k_InFull(k_B))
            {
                continue;
            }
            visited[k_B] = index;
            ++m_Work.m_Visits;
            const auto k_Successors = graph.BlockSuccessors(k_B);
            if (k_Successors.size() >= 2)
            {
                candidates.insert(candidates.end(), k_Successors.begin(), k_Successors.end());
            }
            k_WalkBack(k_B, Checked(blocks[k_B].m_InstrCount));
        }
        std::sort(covers.begin(), covers.end(),
                  [](const Interval& a, const Interval& b)
                  {
                      return a.m_First < b.m_First;
                  });
        m_IntervalStart[index] = Checked(m_Intervals.size());
        for (const auto& cover : covers)
        {
            if (m_Intervals.size() > m_IntervalStart[index] && cover.m_First <= m_Intervals.back().m_Last + 1)
            {
                m_Intervals.back().m_Last = std::max(m_Intervals.back().m_Last, cover.m_Last);
            }
            else
            {
                m_Intervals.push_back(cover);
            }
        }
        charge(1 + covers.size() + candidates.size());
        if (Agni::BorrowInternal::BorrowAborted())
        {
            return;
        }
        m_IntervalStart[index + 1] = Checked(m_Intervals.size());
        for (const uint32_t k_S : candidates)
        {
            if (k_S == k_ExitBlock || m_FirstRecord[k_S] == k_None)
            {
                continue;
            }
            if (deathStamp[k_S] != index && !LiveIndex(index, m_FirstRecord[k_S]))
            {
                deathStamp[k_S] = index;
                deathPairs.emplace_back(k_S, m_SymbolIds[index]);
            }
        }
    }
    m_Work.m_Intervals = m_Intervals.size();
    // CSR tables by counting placement (linear, no sort).
    // `rows_charged` = false: a second table over the same rows (the split full
    // list, whose rows the first half already paid for), so the meter matches one
    // table.
    const auto k_Table =
        [&](const auto& pairs, size_t rows, std::vector<uint32_t>& start, auto& items, bool rowsCharged = true)
    {
        start.assign(rows + 1, 0);
        for (const auto& pair : pairs)
        {
            ++start[pair.first + 1];
        }
        for (size_t row = 0; row < rows; ++row)
        {
            start[row + 1] += start[row];
        }
        items.resize(pairs.size());
        std::vector<uint32_t> fill(start.begin(), start.end() - 1);
        for (const auto& [row, item] : pairs)
        {
            items[fill[row]++] = item;
        }
        charge((rowsCharged ? rows : 0) + pairs.size());
    };
    k_Table(deathPairs, k_Count, m_DeathStart, m_DeathSymbols);
    std::vector<std::pair<uint32_t, int>> plainPairs;
    std::vector<std::pair<uint32_t, int>> addressedPairs;
    for (const auto& pair : fullPairs)
    {
        (Addressed(pair.second) ? addressedPairs : plainPairs).push_back(pair);
    }
    std::vector<bool> fullLoop(k_Count, false);
    for (const auto& pair : fullPairs)
    {
        fullLoop[pair.first] = true;
    }
    k_Table(plainPairs, k_Count, m_PlainStart, m_PlainSymbols);
    k_Table(addressedPairs, k_Count, m_AddressedStart, m_AddressedSymbols, false);
    // Canonical exit points (D187). An instruction is pure when it neither reads
    // nor defines a symbol: liveness after it = before it. c_entry(b) chases
    // wholly pure single-successor blocks (live-in(b) = live-out(b) =
    // live-in(succ)), memoized and stamped against pure cycles; c(s) = c_entry(s)
    // when every instruction up to s's first record point is pure, else that
    // point. Not charged on its own: each block is scanned at most twice (purity
    // prefix, whole-block purity), so the work is bounded by the instructions +
    // blocks the passes above already charged, and the meter (forward-work units)
    // stays unchanged.
    auto pure = [&](const Instruction& instruction)
    {
        switch (instruction.m_Kind)
        {
        case Instruction::Kind::Evaluate:
            return instruction.m_Symbol < 0;
        case Instruction::Kind::Kill:
            return false;
        case Instruction::Kind::Arm:
            return instruction.m_Arm->m_Symbols.empty();
        case Instruction::Kind::Before:
        case Instruction::Kind::After:
            return true;
        }
        return false;
    };
    std::vector<uint32_t> entryCanon(k_Count, k_None);
    std::vector<uint32_t> chaseStamp(k_Count, k_None);
    std::vector<uint32_t> chase;
    auto canonicalEntry = [&](uint32_t start)
    {
        chase.clear();
        uint32_t b = start;
        uint32_t result = k_None;
        while (result == k_None)
        {
            if (entryCanon[b] != k_None)
            {
                result = entryCanon[b];
                break;
            }
            if (chaseStamp[b] == start)
            { // a pure cycle: every block on it has one live-in
                result = m_BlockEntry[b];
                break;
            }
            chaseStamp[b] = start;
            chase.push_back(b);
            const auto k_Succs = graph.BlockSuccessors(b);
            const auto k_Instrs = graph.BlockInstructions(b);
            if (k_Succs.size() != 1 || k_Succs[0] == k_ExitBlock || m_BlockEntry[k_Succs[0]] == k_None ||
                !std::all_of(k_Instrs.begin(), k_Instrs.end(), pure))
            {
                result = m_BlockEntry[b];
                break;
            }
            b = k_Succs[0];
        }
        for (const uint32_t k_VisitedBlock : chase)
        {
            entryCanon[k_VisitedBlock] = result;
        }
        return result;
    };
    std::vector<uint32_t> exitCanon(k_Count, k_None);
    const auto k_Canonical = [&](uint32_t s)
    {
        if (exitCanon[s] == k_None)
        {
            const auto k_Instructions = graph.BlockInstructions(s);
            const uint32_t k_Last = m_FirstRecord[s] - m_BlockEntry[s] - 1; // index of the record
            const bool k_PurePrefix = std::all_of(k_Instructions.begin(), k_Instructions.begin() + k_Last + 1, pure);
            exitCanon[s] = k_PurePrefix ? canonicalEntry(s) : m_FirstRecord[s];
        }
        return exitCanon[s];
    };
    std::vector<std::pair<uint32_t, ExitRow>> exitPairs; // (target block, row)
    std::vector<uint32_t> exitStamp(k_Count, k_None);
    for (uint32_t h = 0; h < k_Count; ++h)
    {
        if (!fullLoop[h])
        {
            continue;
        }
        for (const uint32_t k_S : exits[h])
        {
            if (m_FirstRecord[k_S] != k_None && exitStamp[k_S] != h)
            {
                exitStamp[k_S] = h;
                exitPairs.push_back({k_S, ExitRow{h, k_Canonical(k_S)}});
            }
        }
    }
    k_Table(exitPairs, k_Count, m_ExitStart, m_ExitRows);
    m_Work.m_ExitRows = exitPairs.size();
    {
        std::vector<uint32_t> pointsUsed;
        pointsUsed.reserve(exitPairs.size());
        for (const auto& pair : exitPairs)
        {
            pointsUsed.push_back(pair.second.m_Point);
        }
        std::sort(pointsUsed.begin(), pointsUsed.end());
        m_Work.m_ExitPoints =
            static_cast<uint64_t>(std::unique(pointsUsed.begin(), pointsUsed.end()) - pointsUsed.begin());
    }
    m_Work.m_Deaths = deathPairs.size() + fullPairs.size() + exitPairs.size();

    // Dominators (one pass over reverse postorder, below) and their pre / post
    // numbers for O(1) dominance tests. Unreachable blocks have none.
    std::vector<uint32_t> rpo;
    std::vector<uint32_t> rank(k_Count, k_None);
    {
        std::vector<std::pair<uint32_t, size_t>> dfs{{0, 0}};
        std::vector<bool> seen(k_Count, false);
        seen[0] = true;
        while (!dfs.empty())
        {
            auto& [b, next] = dfs.back();
            const auto k_Succs = graph.BlockSuccessors(b);
            if (next < k_Succs.size())
            {
                const uint32_t k_S = k_Succs[next++];
                if (!seen[k_S])
                {
                    seen[k_S] = true;
                    dfs.emplace_back(k_S, 0);
                }
                continue;
            }
            rpo.push_back(b);
            dfs.pop_back();
        }
        std::reverse(rpo.begin(), rpo.end());
        for (uint32_t i = 0; i < rpo.size(); ++i)
        {
            rank[rpo[i]] = i;
        }
    }
    // Reducible: every predecessor later in RPO sits on a back edge and is
    // dominated by the block, so one RPO pass over the earlier predecessors is
    // exact. idom = their nearest common ancestor, found over jump pointers
    // (Myers 1983: O(1) per block to build, O(log depth) per query; walking the
    // tree up from each predecessor was quadratic on n `return`s / `break`s, each
    // one level deeper). Each query charges the steps it takes.
    m_Idom.assign(k_Count, k_None);
    m_Idom[0] = 0;
    std::vector<uint32_t> depth(k_Count, 0);
    std::vector<uint32_t> jump(k_Count, 0);
    const auto k_Common = [&](uint32_t x, uint32_t y)
    {
        uint64_t steps = 1;
        if (depth[x] < depth[y])
        {
            std::swap(x, y);
        }
        while (depth[x] > depth[y])
        { // lift x to y's depth
            x = depth[jump[x]] >= depth[y] ? jump[x] : m_Idom[x];
            ++steps;
        }
        while (x != y)
        { // same depth -> same jump depths
            if (jump[x] != jump[y])
            {
                x = jump[x];
                y = jump[y];
            }
            else
            {
                x = m_Idom[x];
                y = m_Idom[y];
            }
            ++steps;
        }
        charge(steps);
        return x;
    };
    for (uint32_t i = 1; i < rpo.size(); ++i)
    {
        const uint32_t k_B = rpo[i];
        uint32_t chosen = k_None;
        for (const uint32_t k_P : graph.BlockPredecessors(k_B))
        {
            if (rank[k_P] == k_None || rank[k_P] >= i)
            {
                continue;
            }
            chosen = chosen == k_None ? k_P : k_Common(chosen, k_P);
        }
        m_Idom[k_B] = chosen;
        depth[k_B] = depth[chosen] + 1;
        const uint32_t k_J = jump[chosen];
        jump[k_B] = depth[chosen] - depth[k_J] == depth[k_J] - depth[jump[k_J]] ? jump[k_J] : chosen;
        charge(1);
    }
    std::vector<std::vector<uint32_t>> domChildren(k_Count);
    for (const uint32_t k_B : rpo)
    {
        if (k_B != 0)
        {
            domChildren[m_Idom[k_B]].push_back(k_B);
        }
    }
    m_DomIn.assign(k_Count, k_None);
    m_DomOut.assign(k_Count, k_None);

    // Versions (D173 / D155: whole-symbol defs) + pruned phis (iterated dominance
    // frontier, only where the symbol is live on entry) + def-use by renaming
    // down the dominator tree.
    std::vector<std::vector<uint32_t>> frontier(k_Count);
    for (const uint32_t k_B : rpo)
    {
        const auto k_Preds = graph.BlockPredecessors(k_B);
        if (k_Preds.size() < 2)
        {
            continue;
        }
        for (const uint32_t k_P : k_Preds)
        {
            // A runner that already lists b was walked up to idom(b) by an earlier
            // predecessor.
            for (uint32_t runner = k_P; m_Idom[runner] != k_None && runner != m_Idom[k_B]; runner = m_Idom[runner])
            {
                if (Agni::BorrowInternal::BorrowAborted())
                {
                    return;
                }
                charge(1);
                if (!frontier[runner].empty() && frontier[runner].back() == k_B)
                {
                    break;
                }
                frontier[runner].push_back(k_B);
                if (runner == 0)
                {
                    break;
                }
            }
        }
    }
    m_Versions.push_back({k_None, k_None, k_None, false, {}});
    std::vector<std::vector<uint32_t>> blockPhis(k_Count);
    std::vector<uint32_t> phiStamp(k_Count, k_None);
    for (uint32_t index = 0; index < k_SymbolCount; ++index)
    {
        worklist.clear();
        for (const uint32_t k_Point : defs[index])
        {
            // Def point -> block: the def's block is the last block whose entry <=
            // point.
            const auto k_At = std::upper_bound(order.begin(), order.end(), k_Point,
                                               [&](uint32_t p, uint32_t b)
                                               {
                                                   return p < m_BlockEntry[b];
                                               });
            const uint32_t k_B = *(k_At - 1);
            if (m_Idom[k_B] != k_None)
            {
                worklist.push_back(k_B);
            }
        }
        while (!worklist.empty())
        {
            const uint32_t k_B = worklist.back();
            worklist.pop_back();
            for (const uint32_t k_Join : frontier[k_B])
            {
                if (Agni::BorrowInternal::BorrowAborted())
                {
                    return;
                }
                charge(1);
                if (phiStamp[k_Join] == index || !LiveIndex(index, m_BlockEntry[k_Join]))
                {
                    continue;
                }
                phiStamp[k_Join] = index;
                Version phi{index, k_Join, m_BlockEntry[k_Join], true, {}};
                phi.m_Operands.assign(blocks[k_Join].m_PredCount, k_None);
                blockPhis[k_Join].push_back(Checked(m_Versions.size()));
                m_Versions.push_back(std::move(phi));
                ++m_Work.m_Phis;
                worklist.push_back(k_Join);
            }
        }
    }
    std::unordered_map<uint64_t, uint32_t> edgeSlot; // (pred << 32 | block) -> pred index
    for (uint32_t b = 0; b < k_Count; ++b)
    {
        const auto k_Preds = graph.BlockPredecessors(b);
        for (uint32_t k = 0; k < k_Preds.size(); ++k)
        {
            edgeSlot.emplace((static_cast<uint64_t>(k_Preds[k]) << 32u) | b, k);
        }
    }
    charge(edgeSlot.size());
    std::vector<std::vector<uint32_t>> current(k_SymbolCount);
    std::vector<uint32_t> undo; // symbols pushed, per block frame
    struct Frame
    {
        uint32_t m_Block;
        size_t m_Next, m_UndoMark;
    };
    std::vector<Frame> frames{{0, 0, 0}};
    uint32_t clock = 0;
    auto top = [&](uint32_t index)
    {
        return current[index].empty() ? 0 : current[index].back();
    };
    const auto k_Enter = [&](uint32_t b)
    {
        m_DomIn[b] = clock++;
        for (const uint32_t k_V : blockPhis[b])
        {
            current[m_Versions[k_V].m_Symbol].push_back(k_V);
            undo.push_back(m_Versions[k_V].m_Symbol);
        }
        const auto k_Instructions = graph.BlockInstructions(b);
        for (uint32_t i = 0; i < k_Instructions.size(); ++i)
        {
            const auto& instruction = k_Instructions[i];
            const uint32_t k_Point = m_BlockEntry[b] + 1 + i;
            const auto k_Define = [&](int symbol)
            {
                if (const auto k_Found = m_Symbols.find(symbol); k_Found != m_Symbols.end())
                {
                    current[k_Found->second].push_back(Checked(m_Versions.size()));
                    undo.push_back(k_Found->second);
                    m_Versions.push_back({k_Found->second, b, k_Point, false, {}});
                }
            };
            if (instruction.m_Kind == Instruction::Kind::Evaluate && instruction.m_Symbol >= 0)
            {
                const uint32_t k_Index = m_Symbols.at(instruction.m_Symbol);
                m_Uses.push_back({k_Index, b, k_Point, top(k_Index)});
            }
            else if (instruction.m_Kind == Instruction::Kind::Kill)
            {
                k_Define(instruction.m_Symbol);
            }
            else if (instruction.m_Kind == Instruction::Kind::Arm)
            {
                for (const int k_Symbol : instruction.m_Arm->m_Symbols)
                {
                    k_Define(k_Symbol);
                }
            }
        }
        for (const uint32_t k_S : graph.BlockSuccessors(b))
        {
            if (blockPhis[k_S].empty())
            {
                continue;
            }
            const uint32_t k_Slot = edgeSlot.at((static_cast<uint64_t>(b) << 32u) | k_S);
            for (const uint32_t k_V : blockPhis[k_S])
            {
                m_Versions[k_V].m_Operands[k_Slot] = top(m_Versions[k_V].m_Symbol);
            }
        }
        charge(1 + k_Instructions.size() + blockPhis[b].size());
    };
    k_Enter(0);
    frames.back().m_UndoMark = 0;
    while (!frames.empty())
    {
        if (Agni::BorrowInternal::BorrowAborted())
        {
            return;
        }
        auto& frame = frames.back();
        if (frame.m_Next < domChildren[frame.m_Block].size())
        {
            const uint32_t k_Child = domChildren[frame.m_Block][frame.m_Next++];
            const size_t k_Mark = undo.size();
            k_Enter(k_Child);
            frames.push_back({k_Child, 0, k_Mark});
            continue;
        }
        m_DomOut[frame.m_Block] = clock++;
        while (undo.size() > frame.m_UndoMark)
        {
            current[undo.back()].pop_back();
            undo.pop_back();
        }
        frames.pop_back();
    }
    m_Work.m_Versions = m_Versions.size() - 1;
    m_Work.m_Uses = m_Uses.size();
}

auto Liveness::SymbolIndex(int symbol) const -> uint32_t
{
    const auto k_Found = m_Symbols.find(symbol);
    return k_Found == m_Symbols.end() ? k_None : k_Found->second;
}

auto Liveness::LiveIndex(uint32_t index, uint32_t point) const -> bool
{
    const auto k_Begin = m_Intervals.begin() + m_IntervalStart[index];
    const auto k_End = m_Intervals.begin() + m_IntervalStart[index + 1];
    const auto k_At = std::upper_bound(k_Begin, k_End, point,
                                       [](uint32_t p, const Interval& interval)
                                       {
                                           return p < interval.m_First;
                                       });
    return k_At != k_Begin && (k_At - 1)->m_Last >= point;
}

auto Liveness::Addressed(int symbol) const -> bool
{
    return std::binary_search(m_Graph.m_Addressed.begin(), m_Graph.m_Addressed.end(), symbol);
}

auto Liveness::Live(int symbol, uint32_t point) const -> bool
{
    const uint32_t k_Index = SymbolIndex(symbol);
    return k_Index != k_None && point != k_None && LiveIndex(k_Index, point);
}

auto Liveness::RecordBlock(uint32_t point) const -> uint32_t
{
    if (point == k_None || m_Layout.empty())
    {
        return k_None;
    }
    const auto k_At = std::upper_bound(m_Layout.begin(), m_Layout.end(), point,
                                       [&](uint32_t p, uint32_t b)
                                       {
                                           return p < m_BlockEntry[b];
                                       });
    if (k_At == m_Layout.begin())
    {
        return k_None;
    }
    const uint32_t k_B = *(k_At - 1);
    return m_FirstRecord[k_B] == point ? k_B : k_None;
}

auto Liveness::Dominates(uint32_t a, uint32_t b) const -> bool
{
    return m_DomIn[a] != k_None && m_DomIn[b] != k_None && m_DomIn[a] <= m_DomIn[b] && m_DomOut[b] <= m_DomOut[a];
}

void Liveness::Check() const
{
    if (Agni::BorrowInternal::BorrowAborted())
    {
        return;
    }
    auto fail = [](const char* what)
    {
        Agni::BorrowInternal::FatalBorrowError(std::string("internal error: borrow liveness: ") + what);
    };
    const auto& blocks = m_Graph.m_Blocks;
    std::vector<uint32_t> stamp(m_SymbolIds.size(), k_None);
    for (uint32_t h = 0; h + 1 < m_PlainStart.size(); ++h)
    { // the A split (D186)
        for (const int k_Symbol : FullPlain(h))
        {
            if (Addressed(k_Symbol))
            {
                fail("an addressed symbol in a plain full list");
            }
        }
        for (const int k_Symbol : FullAddressed(h))
        {
            if (!Addressed(k_Symbol))
            {
                fail("a plain symbol in an addressed full list");
            }
        }
    }
    for (uint32_t p = 0; p < blocks.size(); ++p)
    {
        const auto k_Successors = m_Graph.BlockSuccessors(p);
        if (k_Successors.size() < 2)
        {
            continue;
        }
        const uint32_t k_End = m_BlockEntry[p] + blocks[p].m_InstrCount;
        for (const uint32_t k_S : k_Successors)
        {
            if (k_S == k_ExitBlock)
            {
                continue;
            }
            const uint32_t k_Point = m_FirstRecord[k_S];
            if (k_Point != k_None)
            {
                auto candidate = [&](int symbol)
                {
                    stamp[SymbolIndex(symbol)] = k_Point;
                };
                ForEachEdgeDeath(k_Point, candidate);
                ForEachExit(k_Point,
                            [&](uint32_t h, uint32_t c)
                            {
                                // D187: the canonical point answers live() as the record point does.
                                for (const Span k_List : {FullPlain(h), FullAddressed(h)})
                                {
                                    for (const int k_Symbol : k_List)
                                    {
                                        candidate(k_Symbol);
                                        const uint32_t k_Index = SymbolIndex(k_Symbol);
                                        if (LiveIndex(k_Index, k_Point) != LiveIndex(k_Index, c))
                                        {
                                            fail("a canonical exit point disagrees with its record point");
                                        }
                                    }
                                }
                            });
                for (uint32_t i = m_DeathStart[k_S]; i < m_DeathStart[k_S + 1]; ++i)
                {
                    if (LiveIndex(SymbolIndex(m_DeathSymbols[i]), k_Point))
                    {
                        fail("an edge death of a live symbol");
                    }
                }
            }
            for (uint32_t index = 0; index < m_SymbolIds.size(); ++index)
            {
                if (!LiveIndex(index, k_End))
                {
                    continue;
                }
                if (k_Point == k_None)
                {
                    if (!LiveIndex(index, m_BlockEntry[k_S]))
                    {
                        fail("an edge death into a block with no record point");
                    }
                }
                else if (!LiveIndex(index, k_Point) && stamp[index] != k_Point)
                {
                    fail("an edge death missing from its record point");
                }
            }
        }
    }
    for (const auto& use : m_Uses)
    {
        const auto& version = m_Versions[use.m_Version];
        if (use.m_Version == 0)
        {
            continue; // on entry (a parameter) or never defined on the dominating
                      // path
        }
        if (version.m_Symbol != use.m_Symbol)
        {
            fail("a use reads another symbol's version");
        }
        if (!Dominates(version.m_Block, use.m_Block) ||
            (version.m_Block == use.m_Block && version.m_Point >= use.m_Point))
        {
            fail("a version does not dominate its use");
        }
    }
    for (size_t v = 1; v < m_Versions.size(); ++v)
    {
        const auto& version = m_Versions[v];
        if (!version.m_Phi)
        {
            continue;
        }
        if (!LiveIndex(version.m_Symbol, version.m_Point))
        {
            fail("a phi where its symbol is dead");
        }
        const auto k_Preds = m_Graph.BlockPredecessors(version.m_Block);
        for (size_t k = 0; k < k_Preds.size(); ++k)
        {
            const uint32_t k_Operand = version.m_Operands[k];
            if (k_Operand == k_None || k_Operand == 0)
            {
                continue;
            }
            if (m_Versions[k_Operand].m_Symbol != version.m_Symbol ||
                !Dominates(m_Versions[k_Operand].m_Block, k_Preds[k]))
            {
                fail("a phi operand does not dominate its edge");
            }
        }
    }
}

} // namespace Agni::BorrowSsa
