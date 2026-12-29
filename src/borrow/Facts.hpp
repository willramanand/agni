#pragma once

// Borrow export seam (R3d.5, D260; docs/history.md#editor-r3d). Plain facts the
// borrow engine reports at its existing decision points, for editors (move
// markers, loan regions) and tests. Nothing outside the engine reads engine
// state: consumers read these facts only.
//
// Contract (test_borrow_harness.py `FactsTests`): both the dense and
// sparse engines call record_move at each `move` of a whole local
// or field and record_loan at each loan it creates. A null sink (the default)
// costs one thread-local load per hook.

#include <algorithm>
#include <string_view>
#include <tuple>
#include <vector>

#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{
// `move value` at `site`. `certain`: the move happens whenever `site` runs
// (every move expression today; reserved for an engine that reports a
// conditional consume).
struct MoveFact
{
    const Source* m_Source = nullptr;
    Span m_Site, m_Value;
    bool m_Certain = true;
};
// A loan taken at `taken` (`&x` / `&mut x`, or an implicit borrow of a call
// argument). `live`: the reads of a holder (a local carrying the loan) that
// keep the loan live, sorted (R3d.6, D282); filled from `LoanUse` at the end of
// the check.
struct LoanFact
{
    const Source* m_Source = nullptr;
    Span m_Taken;
    bool m_Mut = false;
    std::vector<Span> m_Live;
};
// A read of a holder at `at` while it carries the loan taken at `taken`.
struct LoanUse
{
    const Source* m_Source = nullptr;
    Span m_Taken, m_At;
    bool m_Mut = false;
};
struct BorrowFacts
{
    std::vector<MoveFact> m_Moves;
    std::vector<LoanFact> m_Loans;
    std::vector<LoanUse> m_Uses; // raw reports, folded into `loans[].live` by dedupe_borrow_facts
};

// The sink of the check running on this thread (bodies may check on several
// threads).
inline auto BorrowFactsSink() -> BorrowFacts*&
{
    thread_local BorrowFacts* sink = nullptr;
    return sink;
}
inline void RecordMove(const Source& source, Span site, Span value, bool certain = true)
{
    if (auto* facts = BorrowFactsSink())
    {
        facts->m_Moves.push_back({&source, site, value, certain});
    }
}
inline void RecordLoan(const Source& source, Span taken, bool mut)
{
    if (auto* facts = BorrowFactsSink())
    {
        facts->m_Loans.push_back({&source, taken, mut, {}});
    }
}
inline void RecordLoanUse(const Source& source, Span taken, bool mut, Span at)
{
    if (auto* facts = BorrowFactsSink())
    {
        facts->m_Uses.push_back({&source, taken, at, mut});
    }
}
// Fixpoint passes revisit a body: keep one fact per site, ordered by file then
// position.
inline void DedupeBorrowFacts(BorrowFacts& facts)
{
    const auto k_Key = [](const auto& fact, Span span)
    {
        return std::tuple(std::string_view(fact.m_Source->m_Path), span.m_Start, span.m_End);
    };
    std::ranges::sort(facts.m_Moves, {},
                      [&](const MoveFact& f)
                      {
                          return k_Key(f, f.m_Site);
                      });
    facts.m_Moves.erase(std::ranges::unique(facts.m_Moves, {},
                                            [&](const MoveFact& f)
                                            {
                                                return k_Key(f, f.m_Site);
                                            })
                            .begin(),
                        facts.m_Moves.end());
    // A site may take a shared and an exclusive loan of different places: keep
    // both kinds.
    const auto k_Loan = [&](const LoanFact& f)
    {
        return std::tuple(k_Key(f, f.m_Taken), f.m_Mut);
    };
    std::ranges::sort(facts.m_Loans, {}, k_Loan);
    facts.m_Loans.erase(std::ranges::unique(facts.m_Loans, {}, k_Loan).begin(), facts.m_Loans.end());
    // Holder reads join the loan they name (the loan fact exists: add_loan
    // reports it first).
    for (const auto& use : facts.m_Uses)
    {
        const auto k_Want = std::tuple(k_Key(use, use.m_Taken), use.m_Mut);
        const auto k_At = std::ranges::lower_bound(facts.m_Loans, k_Want, {}, k_Loan);
        if (k_At != facts.m_Loans.end() && k_Loan(*k_At) == k_Want)
        {
            k_At->m_Live.push_back(use.m_At);
        }
    }
    facts.m_Uses.clear();
    for (auto& fact : facts.m_Loans)
    {
        std::ranges::sort(fact.m_Live, {},
                          [](Span s)
                          {
                              return std::tuple(s.m_Start, s.m_End);
                          });
        fact.m_Live.erase(std::ranges::unique(fact.m_Live, {},
                                              [](Span s)
                                              {
                                                  return std::tuple(s.m_Start, s.m_End);
                                              })
                              .begin(),
                          fact.m_Live.end());
    }
}
} // namespace Agni
