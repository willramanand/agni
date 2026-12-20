#ifndef AGNI_SRC_CACHE_STDLIB_SUMMARIES_H_
#define AGNI_SRC_CACHE_STDLIB_SUMMARIES_H_

#include <cstddef>
#include <string>
#include <vector>

#include "cache/summary.h"
#include "cache/summary_records.h"
#include "codegen/reachability.hpp"

namespace crux {

struct Program;
struct Partition;

constexpr size_t std_cache_max_summary_bytes =
    size_t{32} << 20;  // 32 MiB per summary/reach bundle
constexpr size_t std_cache_max_summary_units = 4096;

// Collects project-independent summaries strictly for non-tainted `shipped_std`
// units. Under O2 `cross_unit_inline`, leaves out small copyable helpers
// (`copied_from`) so any caller project can cross-unit-inline them without
// triggering `SummaryStale`.
SummaryFile collect_std_summaries(const Program& program, const Partition& cgus,
                                  const std::vector<std::string>& inputs,
                                  const SummaryCopies* copies = nullptr);

// Collects reachability edges strictly for non-tainted `shipped_std` units,
// keyed by their project-independent `std_predict` digest.
SummaryReachMap collect_std_summary_reach(const Program& program,
                                          const BodySummaries& summaries,
                                          const SummaryReachMap* previous_local,
                                          const SummaryReachMap* previous_std);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_STDLIB_SUMMARIES_H_
