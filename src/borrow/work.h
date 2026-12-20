#ifndef AGNI_SRC_BORROW_WORK_H_
#define AGNI_SRC_BORROW_WORK_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

#include "base/Cancellation.hpp"
#include "borrow/undo.h"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"

namespace Agni::borrow_internal {

// Borrow-check work meter (history.md#borrow-stopgap, D52): units = analysis
// facts touched by the operations whose cost grows with the analysed body
// (State copies, joins, equality tests, unknown() summaries, statement /
// expression visits, |head set| per liveness loop-head visit (D141)). Reset per
// function by BorrowChecker::run; deterministic, so equal programs spend equal
// units on every host.
inline uint64_t& borrow_work() {
  thread_local uint64_t units = 0;
  return units;
}
// The current body's budget (D52, S2): charge() sets borrow_abort() to
// BorrowAbort::work_budget once the meter passes it; BorrowChecker::run turns
// that into E0002. UINT64_MAX outside run() and under scale 0.
inline uint64_t& borrow_budget() {
  thread_local uint64_t units = UINT64_MAX;
  return units;
}
// Non-throwing abort state for borrow checking: replaces internal
// WorkBudgetExceeded / AddressedMiss / Stop exceptions.
enum class BorrowAbort : uint8_t { none, work_budget, addressed_miss, stopped };
inline BorrowAbort& borrow_abort() {
  thread_local BorrowAbort state = BorrowAbort::none;
  return state;
}
inline bool& dovetail_capped() {
  thread_local bool capped = false;
  return capped;
}
inline bool borrow_aborted() { return borrow_abort() != BorrowAbort::none; }
inline bool work_stopped() { return borrow_aborted() || dovetail_capped(); }
inline void record_stop() noexcept { borrow_abort() = BorrowAbort::stopped; }

inline void fail_borrow(Source& source, Diagnostic diagnostic) {
  if (borrow_aborted()) {
    return;
  }
  RecordFailure(source, std::move(diagnostic));
  borrow_abort() = BorrowAbort::stopped;
}

inline void fail_borrow(Source& source, std::string code, std::string message,
                        Span span) {
  if (borrow_aborted()) {
    return;
  }
  fail_borrow(
      source,
      Diagnostic{std::move(code), std::move(message), span, source.Locate(span)});
}

inline void fail_borrow_rule(
    Source& source, diagnostic_rules::Rule rule, Span span, std::string message,
    std::string operation, std::string note, std::string place = {},
    std::initializer_list<diagnostic_rules::LocalOrigin> origins = {}) {
  if (borrow_aborted()) {
    return;
  }
  auto diagnostic =
      diagnostic_rules::error(source, rule, span, std::move(message),
                              std::move(operation), std::move(note));
  auto& facts = *diagnostic.m_Facts;
  facts.m_Place = std::move(place);
  for (const auto& item : origins) {
    if (item.span.m_Start < item.span.m_End && item.span.m_End <= source.m_Text.size()) {
      facts.m_Origin.push_back(
          {item.role, source.Locate(item.span), item.message});
    }
  }
  fail_borrow(source, std::move(diagnostic));
}

// Non-throwing equivalent of crux::recover for borrow/analysis paths.
// Returns true if `body` finished with no abort, false otherwise.
// Leaves borrow_abort() == BorrowAbort::stopped when a stop must propagate
// (bare stop, failure in another source, E0002, or error_limit() reached),
// and preserves work_budget / addressed_miss aborts.
template <typename Body>
bool recover_borrow(Source& source, Body&& body) {
  if (PollCancellationNonThrowing()) {
    RecordThreadCancelled();
    borrow_abort() = BorrowAbort::stopped;
    return false;
  }
  const auto before = LastFailure().m_Count;
  const auto saved_abort = borrow_abort();
  borrow_abort() = BorrowAbort::none;
  body();
  const auto after_abort = borrow_abort();
  if (after_abort == BorrowAbort::none) {
    borrow_abort() = saved_abort;
    return true;
  }
  if (after_abort != BorrowAbort::stopped) {
    return false;
  }
  const auto mark = LastFailure();
  if (mark.m_Count == before || mark.m_Source != &source ||
      source.m_Diagnostics.empty() ||
      source.m_Diagnostics.back().m_Code == "E0002") {
    return false;
  }
  if (const size_t limit = ErrorLimit();
      limit != 0 && source.m_Diagnostics.size() >= limit) {
    borrow_abort() = BorrowAbort::none;
    fail_borrow(source, "E0002", ErrorLimitNote(limit),
                source.m_Diagnostics.back().m_Span);
    return false;
  }
  borrow_abort() = saved_abort;
  return false;
}
[[noreturn]] inline void fatal_borrow_error(std::string_view message) noexcept {
  std::fwrite(message.data(), 1, message.size(), stderr);
  std::fputc('\n', stderr);
  std::abort();
}
// D186 (sp6d3): true while the sparse engine runs a body. Its states may keep
// stale references on a local the holder index dropped (index-only prune,
// sp6d4); the view masks them (a local's references count only while it is
// indexed) at unite, local_mut and ==.
inline bool& stale_masked() {
  thread_local bool on = false;
  return on;
}
// D186 revives (local_mut cleared a stale local's references before a write) in
// the current body run: the forward-work `revives` counter (reset per run).
inline uint64_t& revive_count() {
  thread_local uint64_t count = 0;
  return count;
}
// D188 (sp6d3): a loan whose root is outside A (Graph::addressed) under the
// sparse engine sets borrow_abort() = BorrowAbort::addressed_miss so check_body
// reruns the body dense.
// Calibration (history.md#borrow-stopgap Notes S1, R4a.5, R4a+.7; D144, D445):
// F bounded by D87 (refusal
// <= 10 s Debug CPU on every over-budget shape), k = 16 x the legit corpus's
// max units per source byte (1.97, lowering_mix, sparse engine;
// scripts/borrow_calibrate.py).
inline constexpr uint64_t borrow_work_floor = 5'200'000;
inline constexpr uint64_t borrow_work_per_byte = 32;
// D449 (sp8, D87 DoS bound): k x bytes alone lets a large superlinear body
// scale its refusal work unbounded (k = 32: 1.3 MB refused after 41M units, 14
// s Debug; 5 MB 59 s). A unit costs more CPU in a body with ~10^5 locals (0.36
// -> ~1.3 us Debug), so the ceiling sits at 8M units (16M: 1.3 MB 8.4 s, 5
// MB 19.9 s with ~10 s frontend). A legit body at the corpus's 1.97 u/B fits
// with 2x headroom up to ~2 MB (largest legit body today: 3227 units).
inline constexpr uint64_t borrow_work_ceiling = 8'000'000;
inline uint64_t saturating_multiply(uint64_t a, uint64_t b) {
  return b != 0 && a > UINT64_MAX / b ? UINT64_MAX : a * b;
}
inline uint64_t work_budget(uint64_t source_bytes, uint64_t scale) {
  if (scale == 0) {
    return UINT64_MAX;
  }
  const uint64_t base = std::min(
      borrow_work_ceiling,
      std::max(borrow_work_floor,
               saturating_multiply(borrow_work_per_byte, source_bytes)));
  return saturating_multiply(base, scale);
}
// sp6g3b dovetail (history.md#borrow-sparse sp6 §6): the meter reading at which
// the current H / C attempt stops (UINT64_MAX = no attempt running). Sets
// dovetail_capped() past it; handled by `dovetail` only.
inline uint64_t& dovetail_limit() {
  thread_local uint64_t units = UINT64_MAX;
  return units;
}
// sp7 per-site meter (history.md#borrow-sparse Steps sp7): units split by the
// site that charged them, printed on the forward-work line (reset per body). A
// `SiteScope` names the site for the calls under it (innermost wins);
// everything else is `other` (statements, evaluation, copies). The split never
// changes the total, so budgets and the perf-gate counter stay as they were.
enum class Site : uint8_t { other, version, edge, interval, region, count };
inline std::array<uint64_t, static_cast<size_t>(Site::count)>& site_units() {
  thread_local std::array<uint64_t, static_cast<size_t>(Site::count)> units{};
  return units;
}
inline Site& current_site() {
  thread_local Site site = Site::other;
  return site;
}
struct SiteScope {
  Site saved;
  explicit SiteScope(Site site) : saved(current_site()) {
    current_site() = site;
  }
  ~SiteScope() { current_site() = saved; }
  SiteScope(const SiteScope&) = delete;
  SiteScope& operator=(const SiteScope&) = delete;
};
// D431 (sp7 slice 4): a charge that crosses a running dovetail attempt's limit
// (<= the budget) books only up to the limit and sets dovetail_capped(), so a
// cut attempt pays exactly its cap, not the whole lump it was about to spend.
inline void charge(uint64_t units) {
  if (work_stopped()) {
    return;
  }
  auto& site = site_units()[static_cast<size_t>(current_site())];
  auto& total = borrow_work();
  const uint64_t limit = dovetail_limit();
  const uint64_t next = units > UINT64_MAX - total ? UINT64_MAX : total + units;
  if (next > limit && limit <= borrow_budget()) {
    const uint64_t booked = limit > total ? limit - total : 0;
    site = booked > UINT64_MAX - site ? UINT64_MAX : site + booked;
    total = std::max(total, limit);
    dovetail_capped() = true;
    return;
  }
  site = units > UINT64_MAX - site ? UINT64_MAX : site + units;
  total = next;
  if (total > borrow_budget()) {
    borrow_abort() = BorrowAbort::work_budget;
  }
}
// Runs H and C (same answer, pure but for memo / index fills that are valid
// when cut short) in turns with a doubling cap, so the first to finish decides
// at <= ~4x the cheaper one's units (+ the first cap): H's O(1) accesses never
// pay C's walk and the reverse (reborrows: H; long holder lists: C). The answer
// of a cut attempt is discarded, its units stay charged.
constexpr uint64_t dovetail_first_cap = 16;
// Which side decided and the units cut attempts spent (printed + reset on the
// `forward-work` line; tests pin the dovetail with them).
struct DovetailCounts {
  uint64_t h = 0, c = 0, cut_units = 0;
};
inline DovetailCounts& dovetail_counts() {
  thread_local DovetailCounts counts;
  return counts;
}
template <class H, class C>
auto dovetail(H h_query, C c_query) -> decltype(h_query()) {
  if (work_stopped()) {
    return decltype(h_query()){};
  }
  struct Restore {
    uint64_t limit = dovetail_limit();
    bool capped = std::exchange(dovetail_capped(), false);
    ~Restore() {
      dovetail_limit() = limit;
      dovetail_capped() = dovetail_capped() || capped;
    }
  } restore;
  for (uint64_t cap = dovetail_first_cap;;
       cap = cap > UINT64_MAX / 2 ? UINT64_MAX : cap * 2) {
    for (int side = 0; side < 2; ++side) {
      const uint64_t start = borrow_work();
      const uint64_t end = cap > UINT64_MAX - start ? UINT64_MAX : start + cap;
      // A nested dovetail never lifts an outer attempt's limit (min). D431: the
      // clamp leaves the meter at the limit it hit, so whose cap it was is
      // decided here, before the attempt (`own`), not from the reading after
      // it.
      const bool own = end < restore.limit;
      dovetail_limit() = own ? end : restore.limit;
      dovetail_capped() = false;
      auto answer = side == 0 ? h_query() : c_query();
      if (borrow_aborted()) {
        dovetail_capped() = false;
        return decltype(h_query()){};
      }
      if (!dovetail_capped()) {
        ++(side == 0 ? dovetail_counts().h : dovetail_counts().c);
        return answer;
      }
      dovetail_capped() = false;
      if (!own) {
        dovetail_capped() = true;
        return decltype(h_query()){};
      }
      dovetail_counts().cut_units += borrow_work() - start;
    }
  }
}

// Test hooks' own work (crosscheck, static defs) stays off the meter: units and
// E0002 must not depend on a test hook.
struct MeterPause {
  // sp6h (sp6g3b review): memo / index fills made while paused are undone too,
  // so a hook's rerun never pre-pays the metered pass (borrow/undo.h).
  borrow_undo::MemoUndoScope undo;
  uint64_t work = borrow_work(), budget = borrow_budget(),
           limit = dovetail_limit();
  BorrowAbort abort = borrow_abort();
  bool capped = dovetail_capped();
  std::array<uint64_t, static_cast<size_t>(Site::count)> sites = site_units();
  MeterPause() {
    borrow_budget() = UINT64_MAX;
    dovetail_limit() = UINT64_MAX;
    borrow_abort() = BorrowAbort::none;
    dovetail_capped() = false;
  }
  MeterPause(const MeterPause&) = delete;
  MeterPause& operator=(const MeterPause&) = delete;
  ~MeterPause() {
    borrow_work() = work;
    site_units() = sites;
    borrow_budget() = budget;
    dovetail_limit() = limit;
    if (borrow_abort() != BorrowAbort::stopped) {
      borrow_abort() = abort;
    }
    dovetail_capped() = capped;
  }
};

}  // namespace Agni::borrow_internal

#endif  // AGNI_SRC_BORROW_WORK_H_
