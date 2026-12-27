#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "base/concurrency/AdmissionBudget.hpp"

namespace Agni
{

struct StageScheduleRecord
{
    std::string m_Stage;
    ResourceClass m_ResourceClass = ResourceClass::General;
    std::size_t m_RequestedWorkers = 0;
    std::size_t m_AdmittedWorkers = 0;
    std::size_t m_PeakActiveWorkers = 0;
    std::size_t m_TasksTotal = 0;
    std::size_t m_BatchesDispatched = 0;
    std::uint64_t m_QueueWaitUs = 0;
    std::uint64_t m_WorkUs = 0;
    std::uint64_t m_WallUs = 0;
    std::uint64_t m_IdleWorkerUs = 0;
    std::uint64_t m_CriticalTaskUs = 0;
    std::uint64_t m_BytesReserved = 0;
    std::uint64_t m_LocalFallbacks = 0;
    std::uint64_t m_Failures = 0;
    bool m_MicroBatched = false;
};

[[nodiscard]]
auto SchedulerTraceEnabled() noexcept -> bool;

void SetSchedulerTraceOverrideForTest(std::optional<bool> enabled) noexcept;

void ResetSchedulerTraceForRequest();

void RecordStageSchedule(StageScheduleRecord record);

[[nodiscard]]
auto SnapshotStageSchedules() -> std::vector<StageScheduleRecord>;

} // namespace Agni
