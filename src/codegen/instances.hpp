// R4c c4 (D116, D117): generic fn instances, placed into the CGUs that use them.
#pragma once

#include "codegen/cgu.hpp"
#include "codegen/reachability.hpp"

#include <memory>

namespace crux {
struct PartitionMemo;
struct InstanceVerdictStats;

// Clones + substitutes every instance the CGUs' functions reach, appends each to every CGU that
// uses it (after the CGU's own functions), records the CGU's providing units and marks the
// non-generic functions of units declaring generics as exported (D116). Diagnostics: E0002 when
// instantiation nests past the type nesting limit (polymorphic recursion, D117).
void place_instances(const Program& program, Partition& result);

struct ReachableInstances;
struct ReachablePlan {
    Reachability reach;
    std::unique_ptr<ReachableInstances> state;
    ReachablePlan();
    ~ReachablePlan();
    ReachablePlan(ReachablePlan&&) noexcept;
    ReachablePlan& operator=(ReachablePlan&&) noexcept;
};

// Phase 2: computes whole-program reachability with demand-driven generic instantiation and
// `const for` expansion.
ReachablePlan plan_reachable_instances(const Program& program, Partition& result,
                                       const ReachabilityOptions& opts,
                                       const SummaryReachMap* summary_reach);

// Phase 2: after CGUs are partitioned from `plan.reach`, computes per-CGU instance roots,
// providers, layout_types, and instance shards (or whole-program / copy placement).
void finalize_reachable_instances(const Program& program, Partition& result, ReachablePlan& plan,
                                  const SummaryReachMap* summary_reach,
                                  uint64_t* borrow_work = nullptr);

// L4.2b: partition/placement memo support.
bool instance_recheck_forced();
bool capture_partition_memo(const Program& program, const Partition& result,
                            const ReachablePlan* plan, PartitionMemo& memo);
bool materialize_partition_memo(const Program& program, const PartitionMemo& memo,
                                Partition& result);

// L4.3: latest per-build instance verdict cache statistics (new / reused / invalidated).
InstanceVerdictStats last_instance_verdict_stats();
} // namespace crux
