#pragma once

#include <chrono>
#include <cstdint>

#include "base/FileMetadata.hpp"
#include "cache/StatIndex.hpp"

namespace Agni::DaemonInternal
{

inline auto WallNowNs() -> int64_t
{
    const auto k_Now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(k_Now).count();
}

inline auto StatOutsideRacyWindow(const FileStatMeta& st, int64_t refNs) -> bool
{
    if (st.m_FileIdLo == 0 && st.m_FileIdHi == 0)
    {
        return false;
    }
    if (st.m_MtimeNs <= 0 || st.m_MtimeNs > refNs || (refNs - st.m_MtimeNs) <= k_StatIndexRacilyCleanNs)
    {
        return false;
    }
    if (st.m_CtimeNs > 0 && (st.m_CtimeNs > refNs || (refNs - st.m_CtimeNs) <= k_StatIndexRacilyCleanNs))
    {
        return false;
    }
    return true;
}

} // namespace Agni::DaemonInternal
