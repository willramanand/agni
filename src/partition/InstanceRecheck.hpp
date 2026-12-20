#pragma once

#include <cstdint>
#include <span>

#include "base/OriginWork.hpp"

namespace Agni
{

struct Program;
struct Partition;

// Unmarked instances in the verdict mask have already passed rechecking.
// Missing entries require a full recheck. Always check concrete expansions.
void RecheckInstances(Program& program, const Partition& result, std::span<const uint8_t> needRecheck,
                      uint64_t* borrowWork, OriginCounters counters);

} // namespace Agni
