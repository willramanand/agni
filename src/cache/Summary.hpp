#pragma once

// P2 b4 module summaries (docs/history.md#fast-builds-p2 `## Steps` b4). A unit
// whose inputs match its summary skips checking and borrow-checking its plain
// function bodies: the summary says those bodies passed with no diagnostics and
// no program-wide effect, and holds what the borrow check exports from them
// (each parameter's replacement bit).
//
// The summary file sits in the cache slot and may arrive in a cloned tree
// (untrusted): it is MAC'd under the per-user secret and the MAC is checked
// before any byte is parsed; size, unit, function and parameter counts are
// bounded; the grammar is flat (no nesting, no depth). A prediction is
// re-verified after the borrow check (the unit's full CGU input digest must
// equal the recorded one) and a skipped unit's CGU must hit the store;
// otherwise the build restarts with summaries off (SummaryStale), so a stale or
// wrong summary can cost time, never output.

#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/SummaryStale.hpp"
#include "model/SurfaceHash.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
struct Program;
struct Function;
struct Partition;

// Early-cutoff verification & importer surface key calculation for L4.4 split
// surfaces.
auto SurfaceDepsSatisfied(const UnitSummary& importer,
                          const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates)
    -> bool;
auto ComputeImporterSummaryKey(const Digest& secret, std::string_view context, const Source& importerSource,
                               const std::vector<SurfaceDependency>& deps) -> Digest;
// The source key a unit's body spans are recorded under (stable across builds
// with one context).
auto SummarySourceKey(const Digest& secret, std::string_view context, const Source& source) -> Digest;

// L4.4 / L-OWN.8: verifies after check_borrows that skipped units' consumed
// split surfaces and package-internal inferred receiver views still match
// non-skipped upstream units (else returns SummaryStale).
[[nodiscard]]
auto VerifyPostBorrowSurfaces(const Program& program) -> std::expected<void, SummaryStale>;
// P2 a4b (D-P2.32): what O2 per-module CGUs copied this build
// (Partition::cross_unit_inline): the copied functions (left out of their
// unit's summary, so always checked) and per unit the other units its CGUs
// copied from (recorded as deps).
struct SummaryCopies
{
    std::vector<const Function*> m_Copied;   // ascending, distinct
    std::vector<std::vector<size_t>> m_Deps; // by unit index, ascending
    [[nodiscard]]
    auto Has(const Function* f) const -> bool;
};
// From each CGU's referenced other-unit functions (IrCounts::cross_unit_callees
// or its copy record; nothing = unknown, which only a non-copying build has).
auto CollectSummaryCopies(const Program& program, const Partition& cgus,
                          const std::vector<std::optional<std::vector<std::string>>>& callees) -> SummaryCopies;
// The summary file this build writes: every unit no plain body tainted, with
// `inputs` (by unit index) as each one's input digest.
auto CollectSummaries(const Program& program, const std::vector<std::string>& inputs,
                      const SummaryCopies* copies = nullptr) -> SummaryFile;
} // namespace Agni
