#include "base/concurrency/SchedulerTrace.hpp"

#include <atomic>
#include <cctype>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "platform/Environment.hpp"

namespace Agni
{

namespace
{

auto TraceOverrideSlot() noexcept -> std::atomic<int>&
{
    static std::atomic<int> overrideSlot{-1};
    return overrideSlot;
}

auto TraceEnvCacheSlot() noexcept -> std::atomic<int>&
{
    static std::atomic<int> cachedEnv{-1};
    return cachedEnv;
}

auto ReadSchedulerTraceEnv() noexcept -> int
{
    const auto k_Val = TryEnvironmentValue("AGNI_INTERNAL_SCHED_TRACE");
    if (!k_Val || !*k_Val || (*k_Val)->empty())
    {
        return 0;
    }
    std::string lowered = **k_Val;
    for (char& ch : lowered)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return (lowered == "1" || lowered == "true") ? 1 : 0;
}

auto TraceMutex() noexcept -> std::mutex&
{
    static std::mutex traceMutex;
    return traceMutex;
}

auto TraceRecords() -> std::vector<StageScheduleRecord>&
{
    static std::vector<StageScheduleRecord> records;
    return records;
}

} // namespace

auto SchedulerTraceEnabled() noexcept -> bool
{
    const int k_Override = TraceOverrideSlot().load(std::memory_order_relaxed);
    if (k_Override >= 0)
    {
        return k_Override != 0;
    }
    int cached = TraceEnvCacheSlot().load(std::memory_order_relaxed);
    if (cached < 0)
    {
        cached = ReadSchedulerTraceEnv();
        TraceEnvCacheSlot().store(cached, std::memory_order_relaxed);
    }
    return cached != 0;
}

void SetSchedulerTraceOverrideForTest(std::optional<bool> enabled) noexcept
{
    if (!enabled.has_value())
    {
        TraceOverrideSlot().store(-1, std::memory_order_relaxed);
    }
    else
    {
        TraceOverrideSlot().store(*enabled ? 1 : 0, std::memory_order_relaxed);
    }
}

void ResetSchedulerTraceForRequest()
{
    TraceEnvCacheSlot().store(ReadSchedulerTraceEnv(), std::memory_order_relaxed);
    {
        const std::lock_guard k_Lock(TraceMutex());
        TraceRecords().clear();
    }
    DefaultAdmissionBudget().ResetPeaksForRequest();
}

void RecordStageSchedule(StageScheduleRecord record)
{
    const std::lock_guard k_Lock(TraceMutex());
    TraceRecords().push_back(std::move(record));
}

auto SnapshotStageSchedules() -> std::vector<StageScheduleRecord>
{
    const std::lock_guard k_Lock(TraceMutex());
    return TraceRecords();
}

} // namespace Agni
