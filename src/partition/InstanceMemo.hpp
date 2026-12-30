#pragma once

namespace Agni
{

struct InstanceCounters;
struct Partition;
struct PartitionMemo;
struct Program;
struct ReachablePlan;

// Record the placement only when all providers, layouts and reached
// declarations have stable identities.
auto CapturePartitionMemo(const Program& program, const Partition& result, const ReachablePlan& plan,
                          PartitionMemo& memo) -> bool;

// Failure may leave partial state. The driver discards it before replanning.
auto MaterializePartitionMemo(Program& program, const PartitionMemo& memo, Partition& result, InstanceCounters counters)
    -> bool;

} // namespace Agni
