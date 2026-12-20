#ifndef AGNI_SRC_PARTITION_INSTANCE_ORIGINS_H_
#define AGNI_SRC_PARTITION_INSTANCE_ORIGINS_H_

#include <vector>

namespace crux {

class Instantiator;
struct Program;
struct Partition;

// True for each instance eligible for a canonical standard-library shard.
// User code, unknown symbols and transitively dependent callers stay local.
std::vector<bool> ClassifyStandardInstances(const Program& program,
                                            const Instantiator& instantiator,
                                            const Partition& result);

}  // namespace crux

#endif  // AGNI_SRC_PARTITION_INSTANCE_ORIGINS_H_
