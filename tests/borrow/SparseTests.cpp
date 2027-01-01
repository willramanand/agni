// R4a+ sp6e1 (history.md#borrow-sparse Notes `### sp6e slices`): the per-body
// loan region table
// (`borrow_sparse::Regions`) on its own: base hash-consing, pair union memo,
// keyed phi keep / replace / self-grow, materialize through cycles. Prints "ok"
// and exits 0, or prints the failed check and exits 1.
#include "borrow/Sparse.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <utility>

namespace
{
// A loan set over loans 0..63 as a bitmask (its own interned id).
struct Refs
{
    uint64_t m_Bits = 0;
    Refs() = default;
    Refs(std::initializer_list<int> loans)
    {
        for (const int k_Loan : loans)
        {
            m_Bits |= uint64_t{1} << static_cast<unsigned>(k_Loan);
        }
    }
    auto operator==(const Refs&) const -> bool = default;
};
struct Ops
{
    static void Unite(Refs& mine, const Refs& theirs)
    {
        mine.m_Bits |= theirs.m_Bits;
    }
    static auto Key(const Refs& refs) -> uint64_t
    {
        return refs.m_Bits;
    }
};
using Table = Agni::BorrowSparse::Regions<Refs, Ops>;

auto Failures() -> int&
{
    static int sFailures = 0;
    return sFailures;
}
auto Spent() -> uint64_t&
{
    static uint64_t sSpent = 0;
    return sSpent;
}
auto Limit() -> uint64_t&
{
    static uint64_t sLimit = UINT64_MAX;
    return sLimit;
}
auto Refused() -> bool&
{
    static bool sRefused = false;
    return sRefused;
}
void Check(bool ok, const char* what)
{
    if (!ok)
    {
        std::printf("FAIL %s\n", what);
        ++Failures();
    }
}
} // namespace

static void ChargedCheck();
static void NaryCheck();
static void NitsCheck();
static void FoldCheck();

static void Run()
{
    Table table;
    // Bases: empty -> null; equal sets -> one region.
    Check(table.Base({}) == nullptr, "empty base is null");
    const auto k_A = table.Base({1, 2});
    const auto k_B = table.Base({3});
    Check(k_A && k_A == table.Base({2, 1}), "equal sets share one base");
    Check(k_A != k_B && table.Size() == 2, "distinct sets, two regions");
    const auto& basesBefore = table.MadeBases();
    const auto& basesAgain = table.MadeBases();
    Check(&basesBefore == &basesAgain && basesBefore.size() == 2 && basesBefore[0] == k_A && basesBefore[1] == k_B,
          "MadeBases returns const ref without copying");
    // Unions: identities, one region per unordered pair.
    Check(table.Unite(nullptr, k_A) == k_A && table.Unite(k_A, nullptr) == k_A, "null is the identity");
    Check(table.Unite(k_A, k_A) == k_A, "a + a == a");
    const auto k_Ab = table.Unite(k_A, k_B);
    Check(k_Ab == table.Unite(k_B, k_A) && table.Size() == 3, "pair union memoized, unordered");
    const auto k_Extra = table.Base({5});
    Check(&table.MadeBases() == &basesBefore && basesBefore.size() == 3 && basesBefore[2] == k_Extra,
          "MadeBases reflects appended base in place");
    Check(table.Materialize(k_Ab) == Refs({1, 2, 3}), "union materializes both");
    Check(table.Unite(k_Ab, k_A) == k_Ab, "phi-free superset absorbs its subset (D407)");
    const auto k_C4 = table.Base({4});
    Check(table.Unite(k_Ab, k_C4) != k_Ab && table.Unite(k_Ab, k_C4) != k_C4, "a new loan makes a union");
    // Phis: one operand and no phi -> the operand; several -> the key's region.
    Check(table.Phi({1, 7}, {k_A}, false) == k_A, "single operand, no phi");
    Check(table.Phi({1, 7}, {}, false) == nullptr, "no operand, no phi");
    const auto k_C = table.Base({4});
    const auto k_P = table.Phi({1, 7}, {k_A, k_B}, false);
    Check(k_P && table.Materialize(k_P) == Refs({1, 2, 3}), "phi = its operands");
    // Non-head re-run: this run's operands replace the subs (same region).
    Check(table.Phi({1, 7}, {k_A, k_C}, false) == k_P, "non-head phi keeps its region");
    Check(table.Materialize(k_P) == Refs({1, 2, 4}), "non-head phi takes this run's operands");
    // Loop head (keep): grows, never drops an operand.
    const auto k_H = table.Phi({2, 7}, {k_A, k_B}, true);
    Check(table.Phi({2, 7}, {k_C}, true) == k_H, "head phi keeps its region");
    Check(table.Materialize(k_H) == Refs({1, 2, 3, 4}), "head phi grows");
    // Self operand (flowed back around a loop): grows like a head.
    const auto k_Q = table.Phi({3, 7}, {k_A, k_B}, false);
    Check(table.Phi({3, 7}, {k_Q, k_C}, false) == k_Q, "self phi keeps its region");
    Check(table.Materialize(k_Q) == Refs({1, 2, 3, 4}), "self phi grows, keeps old operands");
    // A different symbol at the same block is a different key.
    Check(table.Phi({3, 8}, {k_A, k_B}, false) != k_Q, "phi keyed by (block, slot)");
    // Materialize through a cycle (h is its own sub's sub).
    const auto k_Loop = table.Phi({4, 1}, {k_H, k_C}, false);
    table.Phi({2, 7}, {k_Loop}, true);
    Check(table.Materialize(k_Loop) == Refs({1, 2, 3, 4}), "cycle materializes once");
    ChargedCheck();
    FoldCheck();
}

// D432 (sp7 slice 4b): `fold` over a summary (the highest loan, memo keyed by
// handle + generation, as the escape / permit memos) == the walk's (`peek`) on
// a cyclic phi DAG with a fixed union under it; after a head grows, the regions
// it reaches miss (their generation moved) and refold to the new value, while
// the fixed ones keep their entries.
static auto Top(const Refs& refs) -> int
{
    int best = -1;
    for (int i = 0; i < 64; ++i)
    {
        if (((refs.m_Bits >> static_cast<unsigned>(i)) & 1u) != 0)
        {
            best = i;
        }
    }
    return best;
}
static void FoldCheck()
{
    Table table;
    std::map<Table::Handle, std::pair<uint64_t, int>> memo;
    int puts = 0;
    const auto k_Summary = [&](Table::Handle region)
    {
        return table.Fold<int>(
            region,
            [&](Table::Handle at) -> const int*
            {
                const auto k_Found = memo.find(at);
                return k_Found != memo.end() && k_Found->second.first == at->m_Generation ? &k_Found->second.second
                                                                                          : nullptr;
            },
            [&](Table::Handle at, const int& value)
            {
                ++puts;
                memo[at] = {at->m_Generation, value};
            },
            [](const Refs& base)
            {
                return Top(base);
            },
            [](int& into, const int& from)
            {
                into = std::max(into, from);
            });
    };
    const auto k_A = table.Base({1});
    const auto k_B = table.Base({2});
    const auto k_C = table.Base({5});
    const auto k_D = table.Base({7});
    const auto k_H = table.Phi({10, 1}, {k_A, k_B}, true);
    const auto k_Inner = table.Phi({11, 1}, {k_H, k_C}, false);
    table.Phi({10, 1}, {k_Inner}, true);    // h <-> inner: one component
    const auto k_U = table.Unite(k_B, k_D); // fixed
    const auto k_Outer = table.Phi({12, 1}, {k_Inner, k_U}, false);
    Check(k_U->m_Fixed && !k_Outer->m_Fixed, "fold: fixed union under a phi");
    Check(k_Summary(k_Outer) == Top(table.Peek(k_Outer)) && k_Summary(k_Outer) == 7, "fold == walk");
    Check(memo.contains(k_U) && memo.contains(k_A) && memo.contains(k_H), "fold memoizes every region");
    Check(memo.at(k_H).second == memo.at(k_Inner).second, "one component, one value");
    const auto k_E = table.Base({9});
    table.Phi({10, 1}, {k_E}, true); // h grows: h, inner, outer marked
    const auto k_Hit = [&](Table::Handle at)
    {
        return memo.at(at).first == at->m_Generation;
    };
    Check(!k_Hit(k_Outer) && !k_Hit(k_Inner) && !k_Hit(k_H), "stale memo misses after changed");
    Check(k_Hit(k_U) && k_Hit(k_A), "fixed entries stay valid");
    puts = 0;
    const int k_Refold = k_Summary(k_Outer);
    Check(k_Refold == Top(table.Peek(k_Outer)) && k_Refold == 9, "refold == walk");
    Check(puts == 4, "refold visits outer, the component and the new base only");
}

// sp6e2: growth is charged (a region 1, a sub edge 1) and footprint == units
// charged for it; a repeat base / union / identity charges nothing; materialize
// 1 per region visited.
void Meter(uint64_t units)
{
    Spent() += units;
}
static void ChargedCheck()
{
    Table table(Meter);
    const auto k_A = table.Base({1});
    const auto k_B = table.Base({2});
    Check(Spent() == 2 && table.Footprint() == 2, "two bases, two units");
    const auto k_Ab = table.Unite(k_A, k_B);
    Check(Spent() == 5 && table.Footprint() == 5, "union: region + 2 edges");
    table.Base({1});
    table.Unite(k_B, k_A);
    table.Unite(k_A, nullptr);
    Check(Spent() == 5, "repeats and identities charge nothing");
    const auto k_C = table.Base({3});
    const auto k_P = table.Phi({1, 1}, {k_A, k_B, k_C}, true);
    Check(Spent() == 10 && table.Footprint() == 10, "phi: region + 3 edges");
    Check(table.Phi({1, 1}, {k_Ab}, true) == k_P, "head phi keeps its region");
    Check(Spent() == 11 && table.Footprint() == 11, "head grows one edge");
    const auto k_Q = table.Phi({2, 1}, {k_A, k_B}, false);
    table.Phi({2, 1}, {k_A, k_C}, false);
    Check(table.Footprint() == 14 && Spent() == 16, "non-head replace keeps footprint = edges held");
    const uint64_t k_Before = Spent();
    table.Materialize(k_Q);
    Check(Spent() == k_Before + 3, "materialize charges per region visited");
    table.Materialize(k_Q);
    Check(Spent() == k_Before + 3, "D411: a valid memo entry is uncharged");
    NaryCheck();
}

// D411: a non-head phi's block join gathers every pair's operands and takes
// them once at end_join; memo entries drop only when a phi under them changes
// (SCC memo).
static void NaryCheck()
{
    Table table(Meter);
    const auto k_A = table.Base({1});
    const auto k_B = table.Base({2});
    const auto k_C = table.Base({3});
    table.BeginJoin();
    const auto k_P = table.Phi({5, 1}, {k_A, k_B}, false);
    Check(table.Phi({5, 1}, {k_P, k_C}, false) == k_P, "later pair keeps the phi");
    table.EndJoin();
    Check(table.Materialize(k_P) == Refs({1, 2, 3}), "three preds, one phi");
    const uint64_t k_Before = Spent();
    const uint64_t k_Held = table.Footprint();
    table.BeginJoin();
    table.Phi({5, 1}, {k_A, k_B}, false);
    table.Phi({5, 1}, {k_P, k_C}, false);
    table.EndJoin();
    Check(Spent() == k_Before && table.Footprint() == k_Held, "same operands: no replace, no charge");
    Check(table.Materialize(k_P) == Refs({1, 2, 3}), "memo kept");
    // a loop: head h over {a, inner}, inner over {h, b}; one SCC
    const auto k_D = table.Base({4});
    const auto k_H = table.Phi({6, 1}, {k_A, k_D}, true);
    table.BeginJoin();
    const auto k_Inner = table.Phi({7, 1}, {k_H, k_B}, false);
    table.EndJoin();
    table.Phi({6, 1}, {k_Inner}, true);
    Check(table.Materialize(k_H) == Refs({1, 2, 4}) && table.Materialize(k_Inner) == Refs({1, 2, 4}),
          "SCC members share loans");
    table.Phi({6, 1}, {k_C}, true); // the head grows: both members' entries drop
    Check(table.Materialize(k_Inner) == Refs({1, 2, 3, 4}), "growth reaches the member's memo");
    // p (unrelated) keeps its entry: materialize uncharged
    const uint64_t k_Kept = Spent();
    table.Materialize(k_P);
    Check(Spent() == k_Kept, "an unrelated phi's memo survives");
    NitsCheck();
}

// D412 (sp6e3 slice 3 review): peek leaves the change marks alone; a budget
// refusal inside a change's charge leaves no valid stale memo entry; super
// edges are kept once per pair.
void Limited(uint64_t units)
{
    Spent() += units;
    if (Spent() > Limit())
    {
        Refused() = true;
    }
}
// A loop h <-> inner, memoized, then the head grows twice; `peek` between the
// growths.
static auto GrowthUnits(bool peek) -> uint64_t
{
    Table table(Meter);
    const auto k_A = table.Base({1});
    const auto k_B = table.Base({2});
    const auto k_H = table.Phi({6, 1}, {k_A, table.Base({4})}, true);
    table.BeginJoin();
    const auto k_Inner = table.Phi({7, 1}, {k_H, k_B}, false);
    table.EndJoin();
    table.Phi({6, 1}, {k_Inner}, true);
    table.Materialize(k_Inner);
    const uint64_t k_Before = Spent();
    table.Phi({6, 1}, {table.Base({3})}, true);
    if (peek)
    {
        Check(table.Peek(k_Inner) == Refs({1, 2, 3, 4}), "peek sees the growth");
    }
    table.Phi({6, 1}, {table.Base({5})}, true);
    return Spent() - k_Before;
}
static void NitsCheck()
{
    Check(GrowthUnits(false) == GrowthUnits(true), "D412: peek (CROSSCHECK) charges nothing later");
    Table table(Limited);
    const auto k_A = table.Base({1});
    const auto k_H = table.Phi({6, 1}, {k_A, table.Base({4})}, true);
    table.BeginJoin();
    const auto k_Inner = table.Phi({7, 1}, {k_H, table.Base({2})}, false);
    table.EndJoin();
    table.Phi({6, 1}, {k_Inner}, true);
    Check(table.Materialize(k_H) == Refs({1, 2, 4}), "memoized loop");
    const auto k_C = table.Base({3});
    Limit() = Spent() + 1; // the new edge fits, the change's marks do not
    Refused() = false;
    table.Phi({6, 1}, {k_C}, true);
    Limit() = UINT64_MAX;
    Check(Refused(), "D412: the change's charge refuses");
    Check(table.Materialize(k_H) == Refs({1, 2, 3, 4}), "D412: no stale memo after a refused change");
    // p and q (replaced outside a block join) alternate over the same mutable
    // operand m: one super entry per pair
    Table plain(Meter);
    const auto k_X = plain.Base({1});
    const auto k_Y = plain.Base({2});
    const auto k_M = plain.Phi({1, 1}, {k_X, plain.Base({4})}, true);
    const auto k_P0 = plain.Phi({8, 1}, {k_M, k_X}, false);
    const auto k_Q0 = plain.Phi({9, 1}, {k_M, k_Y}, false);
    for (int i = 0; i < 4; ++i)
    {
        plain.Phi({8, 1}, {k_M, i % 2 ? k_X : k_Y}, false);
        plain.Phi({9, 1}, {k_M, i % 2 ? k_Y : k_X}, false);
    }
    size_t toP = 0;
    for (const auto* super : k_M->m_Supers)
    {
        toP += super == k_P0;
    }
    Check(k_Q0 != k_P0 && toP == 1, "D412: a super edge is kept once");
}

auto main() -> int
{
    Run();
    if (Failures())
    {
        return 1;
    }
    std::printf("ok borrow regions\n");
    return 0;
}
