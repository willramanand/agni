#ifndef AGNI_SRC_BASE_ORIGIN_WORK_H_
#define AGNI_SRC_BASE_ORIGIN_WORK_H_

#include <cstdint>

namespace crux {

// Per-origin totals shared by request accounting and the passes that
// contribute to it. The driver owns these counters.
struct OriginWork {
  std::uint64_t bodies_checked = 0;
  std::uint64_t borrow_runs = 0;
  std::uint64_t instances_requested = 0;
  std::uint64_t instances_created = 0;
  std::uint64_t partition_keys_recomputed = 0;
};

}  // namespace crux

#endif  // AGNI_SRC_BASE_ORIGIN_WORK_H_
