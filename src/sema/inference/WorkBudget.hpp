#pragma once

#include <cstddef>

namespace Agni
{

// Deterministic per-solve resource caps (§6.1, S03, §10).
struct InferenceLimits
{
    size_t m_MaxNodes = 65536;
    size_t m_MaxConstraintFirings = 4096;
    size_t m_MaxNesting = 64;
    size_t m_MaxPendingObligations = 2048;
    size_t m_MaxScratchSlots = 1024;
};

// Worker-local inference counters for budgeting and observability.
struct InferenceStats
{
    size_t m_NodesInspected = 0;
    size_t m_ConstraintFirings = 0;
    size_t m_MaxNesting = 0;
    size_t m_ObligationsCreated = 0;
    size_t m_ObligationsRetried = 0;
    size_t m_MaxQueueSize = 0;
    size_t m_ScratchSlots = 0;
    size_t m_GenericInstantiations = 0;
    size_t m_Probes = 0;

    [[nodiscard]]
    auto TryConsumeNode(const InferenceLimits& limits, size_t count = 1) noexcept -> bool
    {
        if (count > limits.m_MaxNodes || m_NodesInspected > limits.m_MaxNodes - count)
        {
            return false;
        }
        m_NodesInspected += count;
        return true;
    }

    [[nodiscard]]
    auto TryConsumeConstraintFiring(const InferenceLimits& limits, size_t count = 1) noexcept -> bool
    {
        if (count > limits.m_MaxConstraintFirings || m_ConstraintFirings > limits.m_MaxConstraintFirings - count)
        {
            return false;
        }
        m_ConstraintFirings += count;
        return true;
    }

    [[nodiscard]]
    auto TryEnterNesting(const InferenceLimits& limits, size_t currentDepth) noexcept -> bool
    {
        if (currentDepth > m_MaxNesting)
        {
            m_MaxNesting = currentDepth;
        }
        return currentDepth <= limits.m_MaxNesting;
    }

    [[nodiscard]]
    auto TryConsumeObligation(const InferenceLimits& limits, size_t pendingAfter) noexcept -> bool
    {
        if (pendingAfter > limits.m_MaxPendingObligations)
        {
            return false;
        }
        ++m_ObligationsCreated;
        if (pendingAfter > m_MaxQueueSize)
        {
            m_MaxQueueSize = pendingAfter;
        }
        return true;
    }

    void RecordObligationRetry() noexcept
    {
        ++m_ObligationsRetried;
    }

    [[nodiscard]]
    auto TryConsumeScratchSlots(const InferenceLimits& limits, size_t count = 1) noexcept -> bool
    {
        if (count > limits.m_MaxScratchSlots || m_ScratchSlots > limits.m_MaxScratchSlots - count)
        {
            return false;
        }
        m_ScratchSlots += count;
        return true;
    }

    void RecordGenericInstantiation() noexcept
    {
        ++m_GenericInstantiations;
    }

    void RecordProbe() noexcept
    {
        ++m_Probes;
    }
};

} // namespace Agni
