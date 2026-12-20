#ifndef AGNI_SRC_CACHE_STDLIB_SUMMARIES_H_
#define AGNI_SRC_CACHE_STDLIB_SUMMARIES_H_

#include <cstddef>
#include <string>
#include <vector>

#include "cache/summary.h"
#include "model/body_summaries.h"
#include "model/body_summary.h"
#include "partition/reachability.h"

namespace crux {

struct Program;
struct Partition;

constexpr size_t kStdCacheMaxSummaryBytes =
    size_t{32} << 20;  // 32 MiB per summary/reach bundle
constexpr size_t kStdCacheMaxSummaryUnits = 4096;

// Collects project-independent summaries strictly for non-tainted `shipped_std`
// units. Under O2 `cross_unit_inline`, leaves out small copyable helpers
// (`CopiedFrom`) so any caller project can cross-unit-inline them without
// triggering `SummaryStale`.
SummaryFile CollectStdSummaries(const Program& program, const Partition& cgus,
                                const std::vector<std::string>& inputs,
                                const SummaryCopies* copies = nullptr);

// Collects reachability edges strictly for non-tainted `shipped_std` units,
// keyed by their project-independent `std_predict` digest.
SummaryReachMap CollectStdSummaryReach(const Program& program,
                                       const BodySummaries& summaries,
                                       const SummaryReachMap* previous_local,
                                       const SummaryReachMap* previous_std);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_STDLIB_SUMMARIES_H_
