#ifndef AGNI_SRC_PARTITION_INSTANCE_COUNTERS_H_
#define AGNI_SRC_PARTITION_INSTANCE_COUNTERS_H_

#include <cstddef>

#include "base/OriginWork.hpp"

namespace Agni {

// Borrowed from the driver for one request. Submit totals on the caller
// thread. Parallel clones do not have access to the request counters.
struct InstanceCounters {
  OriginWork* user = nullptr;
  OriginWork* standard = nullptr;

  void RecordReplay(size_t user_work, size_t standard_work) const {
    if (user && user_work > 0) {
      user->instances_requested += user_work;
      user->instances_created += user_work;
    }
    if (standard && standard_work > 0) {
      standard->instances_requested += standard_work;
      standard->instances_created += standard_work;
    }
  }
};

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_INSTANCE_COUNTERS_H_
