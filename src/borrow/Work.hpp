#pragma once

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
#include "borrow/Undo.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

// Borrow-check work meter (history.md#borrow-stopgap, D52): units = analysis
// facts touched by the operations whose cost grows with the analysed body
// (State copies, joins, equality tests, unknown() summaries, statement /
// expression visits, |head set| per liveness loop-head visit (D141)). Reset per
// function by BorrowChecker::run; deterministic, so equal programs spend equal
// units on every host.
inline auto BorrowWork() -> uint64_t&
{
    thread_local uint64_t units = 0;
    return units;
}
// The current body's budget (D52, S2): charge() sets borrow_abort() to
// BorrowAbort::work_budget once the meter passes it; BorrowChecker::run turns
// that into E0002. UINT64_MAX outside run() and under scale 0.
inline auto BorrowBudget() -> uint64_t&
{
    thread_local uint64_t units = UINT64_MAX;
    return units;
}
// Non-throwing abort state for borrow checking: replaces internal
// WorkBudgetExceeded / AddressedMiss / Stop exceptions.
enum class BorrowAbort : uint8_t
{
    None,
    WorkBudget,
    AddressedMiss,
    Stopped
};
inline auto BorrowAbort() -> BorrowAbort&
{
    thread_local enum BorrowAbort state = BorrowAbort::None;
    return state;
}
inline auto DovetailCapped() -> bool&
{
    thread_local bool capped = false;
    return capped;
}
inline auto BorrowAborted() -> bool
{
    return BorrowAbort() != BorrowAbort::None;
}
inline auto WorkStopped() -> bool
{
    return BorrowAborted() || DovetailCapped();
}
inline void RecordStop() noexcept
{
    BorrowAbort() = BorrowAbort::Stopped;
}

inline void FailBorrow(Source& source, Diagnostic diagnostic)
{
    if (BorrowAborted())
    {
        return;
    }
    RecordFailure(source, std::move(diagnostic));
    BorrowAbort() = BorrowAbort::Stopped;
}

inline void FailBorrow(Source& source, std::string code, std::string message, Span span)
{
    if (BorrowAborted())
    {
        return;
    }
    FailBorrow(source, Diagnostic{std::move(code), std::move(message), span, source.Locate(span)});
}

inline void FailBorrowRule(Source& source, DiagnosticRules::Rule rule, Span span, std::string message,
                           std::string operation, std::string note, std::string place = {},
                           std::initializer_list<DiagnosticRules::LocalOrigin> origins = {})
{
    if (BorrowAborted())
    {
        return;
    }
    auto diagnostic =
        DiagnosticRules::Error(source, rule, span, std::move(message), std::move(operation), std::move(note));
    if (!diagnostic.m_Facts.has_value())
    {
        FailBorrow(source, std::move(diagnostic));
        return;
    }
    auto& facts = *diagnostic.m_Facts;
    facts.m_Place = std::move(place);
    for (const auto& item : origins)
    {
        if (item.m_Span.m_Start < item.m_Span.m_End && item.m_Span.m_End <= source.m_Text.size())
        {
            facts.m_Origin.push_back({item.m_Role, source.Locate(item.m_Span), item.m_Message});
        }
    }
    FailBorrow(source, std::move(diagnostic));
}

// Non-throwing equivalent of crux::recover for borrow/analysis paths.
// Returns true if `body` finished with no abort, false otherwise.
// Leaves borrow_abort() == BorrowAbort::stopped when a stop must propagate
// (bare stop, failure in another source, E0002, or error_limit() reached),
// and preserves work_budget / addressed_miss aborts.
template <typename Body>
auto RecoverBorrow(Source& source, Body&& body) -> bool
{
    if (PollCancellationNonThrowing())
    {
        RecordThreadCancelled();
        BorrowAbort() = BorrowAbort::Stopped;
        return false;
    }
    const auto k_Before = LastFailure().m_Count;
    const auto k_SavedAbort = BorrowAbort();
    BorrowAbort() = BorrowAbort::None;
    body();
    const auto k_AfterAbort = BorrowAbort();
    if (k_AfterAbort == BorrowAbort::None)
    {
        BorrowAbort() = k_SavedAbort;
        return true;
    }
    if (k_AfterAbort != BorrowAbort::Stopped)
    {
        return false;
    }
    const auto k_Mark = LastFailure();
    if (k_Mark.m_Count == k_Before || k_Mark.m_Source != &source || source.m_Diagnostics.empty() ||
        source.m_Diagnostics.back().m_Code == "E0002")
    {
        return false;
    }
    if (const size_t k_Limit = ErrorLimit(); k_Limit != 0 && source.m_Diagnostics.size() >= k_Limit)
    {
        BorrowAbort() = BorrowAbort::None;
        FailBorrow(source, "E0002", ErrorLimitNote(k_Limit), source.m_Diagnostics.back().m_Span);
        return false;
    }
    BorrowAbort() = k_SavedAbort;
    return false;
}
[[noreturn]]
inline void FatalBorrowError(std::string_view message) noexcept
{
    std::fwrite(message.data(), 1, message.size(), stderr);
    std::fputc('\n', stderr);
    std::abort();
}
// D186 (sp6d3): true while the sparse engine runs a body. Its states may keep
// stale references on a local the holder index dropped (index-only prune,
// sp6d4); the view masks them (a local's references count only while it is
// indexed) at unite, local_mut and ==.
inline auto StaleMasked() -> bool&
{
    thread_local bool on = false;
    return on;
}
// D186 revives (local_mut cleared a stale local's references before a write) in
// the current body run: the forward-work `revives` counter (reset per run).
inline auto ReviveCount() -> uint64_t&
{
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
inline constexpr uint64_t k_BorrowWorkFloor = 5'200'000;
inline constexpr uint64_t k_BorrowWorkPerByte = 32;
// D449 (sp8, D87 DoS bound): k x bytes alone lets a large superlinear body
// scale its refusal work unbounded (k = 32: 1.3 MB refused after 41M units, 14
// s Debug; 5 MB 59 s). A unit costs more CPU in a body with ~10^5 locals (0.36
// -> ~1.3 us Debug), so the ceiling sits at 8M units (16M: 1.3 MB 8.4 s, 5
// MB 19.9 s with ~10 s frontend). A legit body at the corpus's 1.97 u/B fits
// with 2x headroom up to ~2 MB (largest legit body today: 3227 units).
inline constexpr uint64_t k_BorrowWorkCeiling = 8'000'000;
inline auto SaturatingMultiply(uint64_t a, uint64_t b) -> uint64_t
{
    return b != 0 && a > UINT64_MAX / b ? UINT64_MAX : a * b;
}
inline auto WorkBudget(uint64_t sourceBytes, uint64_t scale) -> uint64_t
{
    if (scale == 0)
    {
        return UINT64_MAX;
    }
    const uint64_t k_Base = std::min(k_BorrowWorkCeiling,
                                     std::max(k_BorrowWorkFloor, SaturatingMultiply(k_BorrowWorkPerByte, sourceBytes)));
    return SaturatingMultiply(k_Base, scale);
}
// sp6g3b dovetail (history.md#borrow-sparse sp6 §6): the meter reading at which
// the current H / C attempt stops (UINT64_MAX = no attempt running). Sets
// dovetail_capped() past it; handled by `dovetail` only.
inline auto DovetailLimit() -> uint64_t&
{
    thread_local uint64_t units = UINT64_MAX;
    return units;
}
// sp7 per-site meter (history.md#borrow-sparse Steps sp7): units split by the
// site that charged them, printed on the forward-work line (reset per body). A
// `SiteScope` names the site for the calls under it (innermost wins);
// everything else is `other` (statements, evaluation, copies). The split never
// changes the total, so budgets and the perf-gate counter stay as they were.
enum class Site : uint8_t
{
    Other,
    Version,
    Edge,
    Interval,
    Region,
    Count
};
inline auto SiteUnits() -> std::array<uint64_t, static_cast<size_t>(Site::Count)>&
{
    thread_local std::array<uint64_t, static_cast<size_t>(Site::Count)> units{};
    return units;
}
inline auto CurrentSite() -> Site&
{
    thread_local Site site = Site::Other;
    return site;
}
struct SiteScope
{
    Site m_Saved;
    explicit SiteScope(Site site) : m_Saved(CurrentSite())
    {
        CurrentSite() = site;
    }
    ~SiteScope()
    {
        CurrentSite() = m_Saved;
    }
    SiteScope(const SiteScope&) = delete;
    auto operator=(const SiteScope&) -> SiteScope& = delete;
};
// D431 (sp7 slice 4): a charge that crosses a running dovetail attempt's limit
// (<= the budget) books only up to the limit and sets dovetail_capped(), so a
// cut attempt pays exactly its cap, not the whole lump it was about to spend.
inline void Charge(uint64_t units)
{
    if (WorkStopped())
    {
        return;
    }
    auto& site = SiteUnits()[static_cast<size_t>(CurrentSite())];
    auto& total = BorrowWork();
    const uint64_t k_Limit = DovetailLimit();
    const uint64_t k_Next = units > UINT64_MAX - total ? UINT64_MAX : total + units;
    if (k_Next > k_Limit && k_Limit <= BorrowBudget())
    {
        const uint64_t k_Booked = k_Limit > total ? k_Limit - total : 0;
        site = k_Booked > UINT64_MAX - site ? UINT64_MAX : site + k_Booked;
        total = std::max(total, k_Limit);
        DovetailCapped() = true;
        return;
    }
    site = units > UINT64_MAX - site ? UINT64_MAX : site + units;
    total = k_Next;
    if (total > BorrowBudget())
    {
        BorrowAbort() = BorrowAbort::WorkBudget;
    }
}
// Runs H and C (same answer, pure but for memo / index fills that are valid
// when cut short) in turns with a doubling cap, so the first to finish decides
// at <= ~4x the cheaper one's units (+ the first cap): H's O(1) accesses never
// pay C's walk and the reverse (reborrows: H; long holder lists: C). The answer
// of a cut attempt is discarded, its units stay charged.
constexpr uint64_t k_DovetailFirstCap = 16;
// Which side decided and the units cut attempts spent (printed + reset on the
// `forward-work` line; tests pin the dovetail with them).
struct DovetailCounts
{
    uint64_t m_H = 0, m_C = 0, m_CutUnits = 0;
};
inline auto DovetailCounts() -> DovetailCounts&
{
    thread_local struct DovetailCounts counts;
    return counts;
}
template <class H, class C>
auto Dovetail(H hQuery, C cQuery) -> decltype(hQuery())
{
    if (WorkStopped())
    {
        return decltype(hQuery()){};
    }
    struct Restore
    {
        uint64_t m_Limit = DovetailLimit();
        bool m_Capped = std::exchange(DovetailCapped(), false);
        ~Restore()
        {
            DovetailLimit() = m_Limit;
            DovetailCapped() = DovetailCapped() || m_Capped;
        }
    } const k_Restore;
    for (uint64_t cap = k_DovetailFirstCap;; cap = cap > UINT64_MAX / 2 ? UINT64_MAX : cap * 2)
    {
        for (int side = 0; side < 2; ++side)
        {
            const uint64_t k_Start = BorrowWork();
            const uint64_t k_End = cap > UINT64_MAX - k_Start ? UINT64_MAX : k_Start + cap;
            // A nested dovetail never lifts an outer attempt's limit (min). D431: the
            // clamp leaves the meter at the limit it hit, so whose cap it was is
            // decided here, before the attempt (`own`), not from the reading after
            // it.
            const bool k_Own = k_End < k_Restore.m_Limit;
            DovetailLimit() = k_Own ? k_End : k_Restore.m_Limit;
            DovetailCapped() = false;
            const auto k_Answer = side == 0 ? hQuery() : cQuery();
            if (BorrowAborted())
            {
                DovetailCapped() = false;
                return decltype(hQuery()){};
            }
            if (!DovetailCapped())
            {
                ++(side == 0 ? DovetailCounts().m_H : DovetailCounts().m_C);
                return k_Answer;
            }
            DovetailCapped() = false;
            if (!k_Own)
            {
                DovetailCapped() = true;
                return decltype(hQuery()){};
            }
            DovetailCounts().m_CutUnits += BorrowWork() - k_Start;
        }
    }
}

// Test hooks' own work (crosscheck, static defs) stays off the meter: units and
// E0002 must not depend on a test hook.
struct MeterPause
{
    // sp6h (sp6g3b review): memo / index fills made while paused are undone too,
    // so a hook's rerun never pre-pays the metered pass (borrow/undo.h).
    BorrowUndo::MemoUndoScope m_Undo;
    uint64_t m_Work = BorrowWork(), m_Budget = BorrowBudget(), m_Limit = DovetailLimit();
    enum BorrowAbort m_Abort = BorrowAbort();
    bool m_Capped = DovetailCapped();
    std::array<uint64_t, static_cast<size_t>(Site::Count)> m_Sites = SiteUnits();
    MeterPause()
    {
        BorrowBudget() = UINT64_MAX;
        DovetailLimit() = UINT64_MAX;
        BorrowAbort() = BorrowAbort::None;
        DovetailCapped() = false;
    }
    MeterPause(const MeterPause&) = delete;
    auto operator=(const MeterPause&) -> MeterPause& = delete;
    ~MeterPause()
    {
        BorrowWork() = m_Work;
        SiteUnits() = m_Sites;
        BorrowBudget() = m_Budget;
        DovetailLimit() = m_Limit;
        if (BorrowAbort() != BorrowAbort::Stopped)
        {
            BorrowAbort() = m_Abort;
        }
        DovetailCapped() = m_Capped;
    }
};

} // namespace Agni::BorrowInternal
