#pragma once

#include <cstdint>

namespace Agni
{

// Per-origin totals shared by request accounting and the passes that
// contribute to it. The driver owns these counters.
struct OriginWork
{
    std::uint64_t m_BodiesChecked = 0;
    std::uint64_t m_BorrowRuns = 0;
    std::uint64_t m_InstancesRequested = 0;
    std::uint64_t m_InstancesCreated = 0;
    std::uint64_t m_PartitionKeysRecomputed = 0;
};

// Optional sinks for one serial request. Workers count locally and the
// coordinator publishes their work only on commit.
struct OriginCounters
{
    OriginWork* m_User = nullptr;
    OriginWork* m_Standard = nullptr;

    [[nodiscard]]
    auto ForUnit(bool shippedStd) const noexcept -> OriginWork*
    {
        return shippedStd ? m_Standard : m_User;
    }
};

} // namespace Agni
