#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "cache/Summary.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "partition/Reachability.hpp"

namespace Agni
{

struct Program;
struct Partition;

constexpr size_t k_StdCacheMaxSummaryBytes = size_t{32} << 20U; // 32 MiB per summary/reach bundle
constexpr size_t k_StdCacheMaxSummaryUnits = 4096;

// Collects project-independent summaries strictly for non-tainted `shipped_std`
// units. Under O2 `cross_unit_inline`, leaves out small copyable helpers
// (`CopiedFrom`) so any caller project can cross-unit-inline them without
// triggering `SummaryStale`.
auto CollectStdSummaries(const Program& program, const Partition& cgus, const std::vector<std::string>& inputs,
                         const SummaryCopies* copies = nullptr) -> SummaryFile;

// Collects reachability edges strictly for non-tainted `shipped_std` units,
// keyed by their project-independent `std_predict` digest.
auto CollectStdSummaryReach(const Program& program, const BodySummaries& summaries,
                            const SummaryReachMap* previousLocal, const SummaryReachMap* previousStd)
    -> SummaryReachMap;

} // namespace Agni
