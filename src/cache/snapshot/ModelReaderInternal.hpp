#pragma once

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
