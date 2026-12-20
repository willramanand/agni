#pragma once

#include <cstdint>

namespace Agni
{

// The caller owns this record through one attempt, including diagnostic stops.
struct BodyCheckRunStats
{
    std::uint64_t m_Tasks = 0;
    std::uint64_t m_Workers = 1;
    std::uint64_t m_Fallbacks = 0;
    std::uint64_t m_DeferredWaves = 0;
    std::uint64_t m_UniqueInstances = 0;
    std::uint64_t m_DedupedInstances = 0;
};

} // namespace Agni
