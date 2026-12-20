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

// Optional sinks for one serial request. Workers count locally and the
// coordinator publishes their work only on commit.
struct OriginCounters {
  OriginWork* user = nullptr;
  OriginWork* standard = nullptr;

  [[nodiscard]] OriginWork* ForUnit(bool shipped_std) const noexcept {
    return shipped_std ? standard : user;
  }
};

}  // namespace crux

#endif  // AGNI_SRC_BASE_ORIGIN_WORK_H_
