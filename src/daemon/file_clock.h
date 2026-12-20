#ifndef AGNI_SRC_DAEMON_FILE_CLOCK_H_
#define AGNI_SRC_DAEMON_FILE_CLOCK_H_

#include <chrono>
#include <cstdint>

#include "base/FileMetadata.hpp"
#include "cache/stat_index.h"

namespace Agni::daemon_internal {

inline int64_t WallNowNs() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

inline bool StatOutsideRacyWindow(const FileStatMeta& st, int64_t ref_ns) {
  if (st.file_id_lo == 0 && st.file_id_hi == 0) {
    return false;
  }
  if (st.mtime_ns <= 0 || st.mtime_ns > ref_ns ||
      (ref_ns - st.mtime_ns) <= kStatIndexRacilyCleanNs) {
    return false;
  }
  if (st.ctime_ns > 0 && (st.ctime_ns > ref_ns ||
                          (ref_ns - st.ctime_ns) <= kStatIndexRacilyCleanNs)) {
    return false;
  }
  return true;
}

}  // namespace Agni::daemon_internal

#endif  // AGNI_SRC_DAEMON_FILE_CLOCK_H_
