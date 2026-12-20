#ifndef AGNI_SRC_PARTITION_INSTANCE_PLAN_H_
#define AGNI_SRC_PARTITION_INSTANCE_PLAN_H_

#include <cstdint>
#include <expected>
#include <memory>

#include "partition/reachability.h"

namespace crux {

struct InstanceCounters;
class Instantiator;
struct Partition;
struct Program;

// Called once per placement, while the instance graph and the diagnostic scope
// are still live. The driver owns persistence and reporting.
using InstanceCheck = void(Program&, const Instantiator&, Partition&,
                           uint64_t*);

// Clone and substitute all instances reached by unpruned codegen units.
// Record providers and exports before checking the specialized bodies.
// E0002 diagnoses polymorphic recursion beyond the type nesting limit.
void PlaceInstances(Program& program, Partition& result,
                    InstanceCounters counters, InstanceCheck& check);

// The plan owns its instantiator until both placement and memo capture
// have finished. The checked program and destination partition outlive it.
struct ReachablePlan {
  Reachability reach;
  std::unique_ptr<Instantiator> instantiator;
  ReachablePlan();
  ~ReachablePlan();
  ReachablePlan(ReachablePlan&&) noexcept;
  ReachablePlan& operator=(ReachablePlan&&) noexcept;
};

// Compute whole-program reachability with demand-driven generic
// instantiation and expansion of concrete constant loops.
[[nodiscard]] std::expected<ReachablePlan, ReachabilityError>
PlanReachableInstances(Program& program, Partition& result,
                       const ReachabilityOptions& opts,
                       const ReachabilityReplay& replay,
                       InstanceCounters counters);

// Place the reached instances after assigning ordinary functions to units.
void FinalizeReachableInstances(Program& program, Partition& result,
                                ReachablePlan& plan,
                                const ReachabilityReplay& replay,
                                InstanceCheck& check,
                                uint64_t* borrow_work = nullptr);

bool InstanceRecheckForced();

}  // namespace crux

#endif  // AGNI_SRC_PARTITION_INSTANCE_PLAN_H_
