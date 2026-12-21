#ifndef AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_INTERNAL_HPP_
#define AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_INTERNAL_HPP_

#include "cache/snapshot/Binary.hpp"

namespace Agni::SnapshotInternal
{

struct DepthGuard
{
    BinReader& m_R;
    bool m_Ok;
    explicit DepthGuard(BinReader& reader) : m_R(reader), m_Ok(reader.EnterDepth())
    {
    }
    ~DepthGuard()
    {
        if (m_Ok)
        {
            m_R.LeaveDepth();
        }
    }
    DepthGuard(const DepthGuard&) = delete;
    auto operator=(const DepthGuard&) -> DepthGuard& = delete;
};

} // namespace Agni::SnapshotInternal

#endif // AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_INTERNAL_HPP_
