#include "borrow/options/BorrowOptions.hpp"

#include <charconv>
#include <cstdint>
#include <string_view>
#include <system_error>

namespace Agni::Borrow
{

namespace
{
constexpr std::uint64_t k_DefaultSmallBodyBytes = 2048;
} // namespace

// sp6g2b: lists holder `key` (a local symbol, RefRegions::kDeferred / kHeld)
// under `refs`' region in the region -> holders index the C side reads (sparse
// engine only: no table else). `site` names the call site for the test fault
// below. Test hook (sp6g3): AGNI_INTERNAL_BORROW_SPARSE_FAULT=note_<site> drops
// every index note from that one call site, so CROSSCHECK's
// `check_holder_index` (E9000 'a live holder is missing') is shown firing per
// site (test_sparse_holder_index_fault).
[[nodiscard]]
auto ParseSkippedNote(std::string_view value) noexcept -> NoteSite
{
    if (value == "note_join_deferred")
    {
        return NoteSite::JoinDeferred;
    }
    if (value == "note_join_local")
    {
        return NoteSite::JoinLocal;
    }
    if (value == "note_reinstate")
    {
        return NoteSite::Reinstate;
    }
    if (value == "note_retain")
    {
        return NoteSite::Retain;
    }
    if (value == "note_store")
    {
        return NoteSite::Store;
    }
    if (value == "note_defer")
    {
        return NoteSite::Defer;
    }
    if (value == "note_field")
    {
        return NoteSite::Field;
    }
    return NoteSite::None;
}

// Test hook (sp6b): AGNI_INTERNAL_BORROW_SPARSE_FAULT=1 makes the sparse engine
// raise E9000 on every body whose analyse() returned without an error, so a
// harness test can show `borrow_diff --oracle` sees a difference. A body
// analyse() rejected (any error, E0002 included) keeps its own first error. The
// fault is raised before the cross-function E0210 destructor pass, which still
// runs on the faulted bodies. Reject only: it can never turn a rejected program
// into an accepted one. Ignored by the dense engine. `=replay` (D183) raises
// the same fault but lets check_body replay it dense like a real reject, so a
// test reaches the "dense accepts a sparse reject" branch (the fault stays the
// body's diagnostic). `=replay_stop` (sp6d3) is `=replay` whose dense replay
// throws a bare Stop that adds nothing, so a test shows the sparse diagnostics
// survive. `=addressed` (D188) raises no E9000: the sparse engine runs with A =
// {}, so every local-rooted loan misses the A guard and the body reruns dense
// (its result is the body's).
// `=close` (sp6g2b) raises no E9000: the sparse store check lets a reference
// escape to a shallower scope (no E0204 at the store), so the scope close meets
// a live outliving loan and raises E0204 itself, CROSSCHECK comparing close H
// == C on a non-null loan (user code reaches no such close: the store check
// always fires first). Reject only (the store still escapes).
// `=edges` (sp6g3b) records no child-loan edge, so CROSSCHECK's I7 permits hook
// (`borrow`) raises E9000 at the first reference taken through another one.
// static_m (sp6h): static-defs rows without M (no slot class / call reach), so
// the hook's E9000 on an indirect write can be shown. permit_fold (sp7g): a
// permits_of fold miss adds a bogus permit id, so CROSSCHECK's fold ==
// per-reference scan compare is shown firing (E9000); without CROSSCHECK the
// forced E9000 above. oracle (HX1.2, D1002): oracle_verify treats the first
// live local it compares as differing from the dense oracle (a seeded
// mismatch), so a test shows the D410 compare raises E9000; no forced E9000
// otherwise (CROSSCHECK only: without it no oracle pass runs). lost (F4
// review): every borrowed call result drops its loans before availability is
// judged, so a test shows the lost-loan guard (E9000) firing, for a whole
// result and for a pruned variant; no forced E9000 otherwise. Both engines.
[[nodiscard]]
auto ParseFault(std::string_view value) noexcept -> Fault
{
    if (value == "1")
    {
        return Fault::On;
    }
    if (value == "replay")
    {
        return Fault::Replay;
    }
    if (value == "replay_stop")
    {
        return Fault::ReplayStop;
    }
    if (value == "addressed")
    {
        return Fault::Addressed;
    }
    if (value == "close")
    {
        return Fault::Close;
    }
    if (value == "edges")
    {
        return Fault::Edges;
    }
    if (value == "static_m")
    {
        return Fault::StaticM;
    }
    if (value == "permit_fold")
    {
        return Fault::PermitFold;
    }
    if (value == "oracle")
    {
        return Fault::Oracle;
    }
    if (value == "lost")
    {
        return Fault::Lost;
    }
    return Fault::Off;
}

// The env value that selected `fault` (the forced E9000 message names it).
[[nodiscard]]
auto FaultName(Fault fault) noexcept -> const char*
{
    switch (fault)
    {
    case Fault::Off:
        return "off";
    case Fault::On:
        return "1";
    case Fault::Replay:
        return "replay";
    case Fault::ReplayStop:
        return "replay_stop";
    case Fault::Addressed:
        return "addressed";
    case Fault::Close:
        return "close";
    case Fault::Edges:
        return "edges";
    case Fault::StaticM:
        return "static_m";
    case Fault::PermitFold:
        return "permit_fold";
    case Fault::Oracle:
        return "oracle";
    case Fault::Lost:
        return "lost";
    }
    return "?";
}

// D452 (R4a+ perf carry, D177 fallback): a body of at most this many source
// bytes is checked by the dense engine (the D176 oracle), which skips the
// sparse engine's fixed per-body cost (phase 2 re-run, region tables) that
// dominates small bodies. Dense work on a small body is bounded by its size and
// the same per-body budget; a dense E0002 reruns the body sparse with a fresh
// budget (D403-like, total <= 2 budgets). AGNI_INTERNAL_BORROW_SMALL=<bytes>
// sets the cutoff (0 = off: every body sparse, what the sparse-engine tests
// pin). Off while a sparse test hook runs (CROSSCHECK, SPARSE_FAULT) or an
// engine is forced (DENSE=1, the fuzz override).
[[nodiscard]]
auto ParseSmallBodyBytes(std::string_view value) noexcept -> std::uint64_t
{
    if (value.empty())
    {
        return k_DefaultSmallBodyBytes;
    }
    // std::from_chars accepts ASCII digits only for unsigned integers and checks
    // full consumption plus overflow through UINT64_MAX.
    std::uint64_t parsed = 0;
    const char* const k_Begin = value.data();
    const char* const k_End = k_Begin + value.size();
    const auto [k_Ptr, k_Error] = std::from_chars(k_Begin, k_End, parsed);
    if (k_Error != std::errc{} || k_Ptr != k_End)
    {
        return k_DefaultSmallBodyBytes;
    }
    return parsed;
}

[[nodiscard]]
auto BorrowOptions::UseDenseForSmallBody(std::uint64_t bytes) const noexcept -> bool
{
    return !m_Crosscheck && m_Fault == Fault::Off && m_SkippedSite == NoteSite::None && !m_Forced &&
           m_Engine == Engine::Sparse && m_SmallBodyBytes > 0 && bytes <= m_SmallBodyBytes;
}

} // namespace Agni::Borrow
