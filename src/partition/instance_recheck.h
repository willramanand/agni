#ifndef AGNI_SRC_PARTITION_INSTANCE_RECHECK_H_
#define AGNI_SRC_PARTITION_INSTANCE_RECHECK_H_

#include <cstdint>
#include <span>

#include "base/OriginWork.hpp"

namespace Agni {

struct Program;
struct Partition;

// Unmarked instances in the verdict mask have already passed rechecking.
// Missing entries require a full recheck. Always check concrete expansions.
void RecheckInstances(Program& program, const Partition& result,
                      std::span<const uint8_t> need_recheck,
                      uint64_t* borrow_work, OriginCounters counters);

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_INSTANCE_RECHECK_H_
