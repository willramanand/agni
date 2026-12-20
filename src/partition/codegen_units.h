#ifndef AGNI_SRC_PARTITION_CODEGEN_UNITS_H_
#define AGNI_SRC_PARTITION_CODEGEN_UNITS_H_

namespace crux {

struct Partition;
struct Program;
struct Reachability;

enum class InstancePlacement { kOwned, kCopies };

enum class PartitionStrategy { kPerUnit, kWholeProgram, kCrossUnit };

void InitializePartition(const Program& program, Partition& result,
                         PartitionStrategy strategy,
                         InstancePlacement placement);
void DiscardPartitionReplay(Program& program, Partition& result,
                            PartitionStrategy strategy,
                            InstancePlacement placement);
void MarkConformanceExports(const Program& program, Partition& result);
// Group live functions in program order. Split large modules into deterministic
// buckets and keep poll functions next to their owning async functions.
void BuildCodegenUnits(const Program& program, Partition& result,
                       PartitionStrategy strategy, const Reachability* reach);
void IndexPlacedInstances(Partition& result);
void PopulateMemoryNames(const Program& program, Partition& result);

}  // namespace crux

#endif  // AGNI_SRC_PARTITION_CODEGEN_UNITS_H_
