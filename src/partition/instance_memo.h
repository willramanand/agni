#ifndef AGNI_SRC_PARTITION_INSTANCE_MEMO_H_
#define AGNI_SRC_PARTITION_INSTANCE_MEMO_H_

namespace Agni {

struct InstanceCounters;
struct Partition;
struct PartitionMemo;
struct Program;
struct ReachablePlan;

// Record the placement only when all providers, layouts and reached
// declarations have stable identities.
bool CapturePartitionMemo(const Program& program, const Partition& result,
                          const ReachablePlan& plan, PartitionMemo& memo);

// Failure may leave partial state. The driver discards it before replanning.
bool MaterializePartitionMemo(Program& program, const PartitionMemo& memo,
                              Partition& result, InstanceCounters counters);

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_INSTANCE_MEMO_H_
