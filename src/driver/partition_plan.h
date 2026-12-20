#ifndef AGNI_SRC_DRIVER_PARTITION_PLAN_H_
#define AGNI_SRC_DRIVER_PARTITION_PLAN_H_

#include <cstdint>
#include <expected>
#include <string>

#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"

namespace Agni {

struct Program;
struct SummaryReachMap;

// D33 / D-P2.30: O0, O1, and O2 (default `O2Cgus::kModule`) -> one CGU per live
// unit, in program.order (or per bucket of a unit over 64 KB, D36); order =
// (program.order position, bucket). Dead units (with 0 reachable non-generic
// functions and 0 reachable statics, except unit 0) emit 0 CGUs when
// reachability pruning is active; live summary-eligible units retain all their
// non-generic functions/statics stably so module summaries and CGU keys stay
// caller-independent.
Partition PlanPartition(Program& program, int opt_level);
Partition PlanPartition(Program& program, int opt_level,
                        const ReachabilityOptions& reach_opts,
                        const SummaryReachMap* summary_reach = nullptr,
                        uint64_t* borrow_work = nullptr);
[[nodiscard]] std::expected<Partition, ReachabilityError> TryPlanPartition(
    Program& program, int opt_level, const ReachabilityOptions& reach_opts,
    const SummaryReachMap* summary_reach = nullptr,
    uint64_t* borrow_work = nullptr);

}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_PARTITION_PLAN_H_
