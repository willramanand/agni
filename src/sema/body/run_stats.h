#ifndef AGNI_SRC_SEMA_BODY_RUN_STATS_H_
#define AGNI_SRC_SEMA_BODY_RUN_STATS_H_

#include <cstdint>

namespace Agni {

// The caller owns this record through one attempt, including diagnostic stops.
struct BodyCheckRunStats {
  std::uint64_t tasks = 0;
  std::uint64_t workers = 1;
  std::uint64_t fallbacks = 0;
  std::uint64_t deferred_waves = 0;
  std::uint64_t unique_instances = 0;
  std::uint64_t deduped_instances = 0;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_RUN_STATS_H_
