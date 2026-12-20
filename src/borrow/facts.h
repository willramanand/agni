#ifndef AGNI_SRC_BORROW_FACTS_H_
#define AGNI_SRC_BORROW_FACTS_H_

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

namespace Agni {
// `move value` at `site`. `certain`: the move happens whenever `site` runs
// (every move expression today; reserved for an engine that reports a
// conditional consume).
struct MoveFact {
  const Source* source = nullptr;
  Span site, value;
  bool certain = true;
};
// A loan taken at `taken` (`&x` / `&mut x`, or an implicit borrow of a call
// argument). `live`: the reads of a holder (a local carrying the loan) that
// keep the loan live, sorted (R3d.6, D282); filled from `LoanUse` at the end of
// the check.
struct LoanFact {
  const Source* source = nullptr;
  Span taken;
  bool mut = false;
  std::vector<Span> live;
};
// A read of a holder at `at` while it carries the loan taken at `taken`.
struct LoanUse {
  const Source* source = nullptr;
  Span taken, at;
  bool mut = false;
};
struct BorrowFacts {
  std::vector<MoveFact> moves;
  std::vector<LoanFact> loans;
  std::vector<LoanUse>
      uses;  // raw reports, folded into `loans[].live` by dedupe_borrow_facts
};

// The sink of the check running on this thread (bodies may check on several
// threads).
inline BorrowFacts*& borrow_facts_sink() {
  thread_local BorrowFacts* sink = nullptr;
  return sink;
}
inline void record_move(const Source& source, Span site, Span value,
                        bool certain = true) {
  if (auto* facts = borrow_facts_sink()) {
    facts->moves.push_back({&source, site, value, certain});
  }
}
inline void record_loan(const Source& source, Span taken, bool mut) {
  if (auto* facts = borrow_facts_sink()) {
    facts->loans.push_back({&source, taken, mut, {}});
  }
}
inline void record_loan_use(const Source& source, Span taken, bool mut,
                            Span at) {
  if (auto* facts = borrow_facts_sink()) {
    facts->uses.push_back({&source, taken, at, mut});
  }
}
// Fixpoint passes revisit a body: keep one fact per site, ordered by file then
// position.
inline void dedupe_borrow_facts(BorrowFacts& facts) {
  const auto key = [](const auto& fact, Span span) {
    return std::tuple(std::string_view(fact.source->m_Path), span.m_Start,
                      span.m_End);
  };
  std::ranges::sort(facts.moves, {},
                    [&](const MoveFact& f) { return key(f, f.site); });
  facts.moves.erase(
      std::ranges::unique(facts.moves, {},
                          [&](const MoveFact& f) { return key(f, f.site); })
          .begin(),
      facts.moves.end());
  // A site may take a shared and an exclusive loan of different places: keep
  // both kinds.
  const auto loan = [&](const LoanFact& f) {
    return std::tuple(key(f, f.taken), f.mut);
  };
  std::ranges::sort(facts.loans, {}, loan);
  facts.loans.erase(std::ranges::unique(facts.loans, {}, loan).begin(),
                    facts.loans.end());
  // Holder reads join the loan they name (the loan fact exists: add_loan
  // reports it first).
  for (const auto& use : facts.uses) {
    const auto want = std::tuple(key(use, use.taken), use.mut);
    const auto at = std::ranges::lower_bound(facts.loans, want, {}, loan);
    if (at != facts.loans.end() && loan(*at) == want) {
      at->live.push_back(use.at);
    }
  }
  facts.uses.clear();
  for (auto& fact : facts.loans) {
    std::ranges::sort(fact.live, {},
                      [](Span s) { return std::tuple(s.m_Start, s.m_End); });
    fact.live.erase(
        std::ranges::unique(fact.live, {},
                            [](Span s) { return std::tuple(s.m_Start, s.m_End); })
            .begin(),
        fact.live.end());
  }
}
}  // namespace Agni

#endif  // AGNI_SRC_BORROW_FACTS_H_
