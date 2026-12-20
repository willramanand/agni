#ifndef AGNI_SRC_DAEMON_FILE_CLOCK_H_
#define AGNI_SRC_DAEMON_FILE_CLOCK_H_

#include <chrono>
#include <cstdint>

#include "cache/stat_index.h"
#include "platform/file_stat.h"

namespace crux::daemon_internal {

inline int64_t wall_now_ns() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

inline bool stat_outside_racy_window(const FileStatMeta& st, int64_t ref_ns) {
  if (st.file_id_lo == 0 && st.file_id_hi == 0) {
    return false;
  }
  if (st.mtime_ns <= 0 || st.mtime_ns > ref_ns ||
      (ref_ns - st.mtime_ns) <= stat_index_racily_clean_ns) {
    return false;
  }
  if (st.ctime_ns > 0 &&
      (st.ctime_ns > ref_ns ||
       (ref_ns - st.ctime_ns) <= stat_index_racily_clean_ns)) {
    return false;
  }
  return true;
}

}  // namespace crux::daemon_internal

#endif  // AGNI_SRC_DAEMON_FILE_CLOCK_H_
