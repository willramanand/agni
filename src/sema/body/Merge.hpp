#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "sema/body/InstanceRequest.hpp"
#include "sema/body/Result.hpp"

namespace Agni
{

struct Program;

struct BodyMergeStats
{
    size_t m_TasksMerged = 0;
    size_t m_StoppedCount = 0;
    size_t m_SymbolOverflowCount = 0;
    size_t m_DiagnosticsMerged = 0;
    size_t m_WarningsMerged = 0;
    size_t m_UniqueInstancesCommitted = 0;
    size_t m_DuplicateInstancesDeduped = 0;
    size_t m_ClosuresCommitted = 0;
    size_t m_AsyncPollsCommitted = 0;
    size_t m_EffectsMerged = 0;
    BodyTelemetry m_Telemetry{};
};

auto MergeBodyResults(
    Program& program, std::vector<BodyResult>& results,
    const std::function<void(const BodyResult&, const DeferredInstanceRequest&)>& onUniqueInstance = {},
    const std::function<void(const BodyResult&)>& onUnitEffects = {}) -> BodyMergeStats;

} // namespace Agni
