#pragma once

#include <chrono>
#include <cstdint>

#include "base/FileMetadata.hpp"
#include "cache/StatIndex.hpp"

namespace Agni::daemon_internal {

inline int64_t WallNowNs() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

inline bool StatOutsideRacyWindow(const FileStatMeta& st, int64_t ref_ns) {
  if (st.m_FileIdLo == 0 && st.m_FileIdHi == 0) {
    return false;
  }
  if (st.m_MtimeNs <= 0 || st.m_MtimeNs > ref_ns ||
      (ref_ns - st.m_MtimeNs) <= kStatIndexRacilyCleanNs) {
    return false;
  }
  if (st.m_CtimeNs > 0 && (st.m_CtimeNs > ref_ns ||
                          (ref_ns - st.m_CtimeNs) <= kStatIndexRacilyCleanNs)) {
    return false;
  }
  return true;
}

}  // namespace Agni::daemon_internal
