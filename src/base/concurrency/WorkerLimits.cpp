#include "base/concurrency/WorkerLimits.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

#include "platform/Environment.hpp"
#include "support/count/ParseCount.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep

// The SDK declarations require the Windows types above.
#include <sysinfoapi.h>
#elif defined(__linux__)
#include <sched.h>

#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#endif

namespace Agni
{

namespace
{
auto FrontendJobsSlot() noexcept -> std::atomic<size_t>&
{
    static std::atomic<size_t> frontendJobs{0};
    return frontendJobs;
}
auto EnvJobsOverride() -> std::optional<size_t>
{
    if (const auto k_Forced = TryAgniEnv("JOBS"); k_Forced && *k_Forced)
    {
        if (const auto k_Parsed = Agni::ParseCount(**k_Forced); k_Parsed && *k_Parsed > 0)
        {
            return k_Parsed;
        }
    }
    return std::nullopt;
}

auto HeadroomBudget() -> size_t
{
    const size_t k_Avail = AvailableCpus();
    if (k_Avail >= 16)
    {
        return k_Avail - 4;
    }
    if (k_Avail >= 8)
    {
        return k_Avail - 2;
    }
    if (k_Avail >= 4)
    {
        return k_Avail - 1;
    }
    return k_Avail;
}

auto ComputePhysicalCpus() -> size_t
{
#ifdef _WIN32
    DWORD len = 0;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len) &&
        GetLastError() == ERROR_INSUFFICIENT_BUFFER && len > 0)
    {
        const size_t k_ElemSize = sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX);
        const size_t k_Count = (static_cast<size_t>(len) + k_ElemSize - 1) / k_ElemSize;
        std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX> buffer(k_Count);
        if (GetLogicalProcessorInformationEx(RelationProcessorCore, buffer.data(), &len) && len > 0)
        {
            std::vector<uint8_t> raw(len);
            std::memcpy(raw.data(), buffer.data(), len);
            size_t cores = 0;
            size_t offset = 0;
            while (offset < len)
            {
                SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX info{};
                const size_t k_CopyBytes = std::min(sizeof(info), static_cast<size_t>(len) - offset);
                std::memcpy(&info, raw.data() + offset, k_CopyBytes);
                if (info.Relationship == RelationProcessorCore)
                {
                    ++cores;
                }
                if (info.Size == 0)
                {
                    break;
                }
                offset += info.Size;
            }
            if (cores > 0)
            {
                return cores;
            }
        }
    }
#elif defined(__linux__)
    std::ifstream in("/proc/cpuinfo");
    if (in)
    {
        std::set<std::pair<int, int>> cores;
        int physId = -1;
        int coreId = -1;
        std::string line;
        const auto k_Flush = [&]
        {
            if (physId >= 0 && coreId >= 0)
            {
                cores.emplace(physId, coreId);
            }
            physId = -1;
            coreId = -1;
        };
        while (std::getline(in, line))
        {
            if (line.empty())
            {
                k_Flush();
                continue;
            }
            const auto k_Colon = line.find(':');
            if (k_Colon == std::string::npos)
            {
                continue;
            }
            std::string_view key(line.data(), k_Colon);
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
            {
                key.remove_suffix(1);
            }
            std::string_view val(line.data() + k_Colon + 1, line.size() - k_Colon - 1);
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
            {
                val.remove_prefix(1);
            }
            if (key == "physical id")
            {
                if (const auto k_N = Agni::ParseCount(val))
                {
                    physId = static_cast<int>(*k_N);
                }
            }
            else if (key == "core id")
            {
                if (const auto k_N = Agni::ParseCount(val))
                {
                    coreId = static_cast<int>(*k_N);
                }
            }
        }
        k_Flush();
        if (!cores.empty())
        {
            return cores.size();
        }
    }
#endif
    return AvailableCpus();
}

} // namespace
auto AvailableCpus() -> size_t
{
    const size_t k_Hardware = std::max<size_t>(1, std::thread::hardware_concurrency());
#ifdef _WIN32
    // One processor group: the process mask is the whole answer. Several groups
    // (> 64 logical CPUs): the mask covers one group only, so the hardware count
    // stands.
    DWORD_PTR process = 0;
    DWORD_PTR system = 0;
    if (GetActiveProcessorGroupCount() == 1 && GetProcessAffinityMask(GetCurrentProcess(), &process, &system) &&
        process != 0)
    {
        return std::min(k_Hardware, static_cast<size_t>(std::popcount(static_cast<uint64_t>(process))));
    }
#elif defined(__linux__)
    // taskset / cgroup cpusets; hardware_concurrency (get_nprocs) ignores them.
    // More CPUs than a cpu_set_t holds -> EINVAL -> the hardware count.
    cpu_set_t set{};
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) == 0)
    {
        const int k_Allowed = CPU_COUNT(&set);
        if (k_Allowed > 0)
        {
            return std::min(k_Hardware, static_cast<size_t>(k_Allowed));
        }
    }
#endif
    return k_Hardware;
}

auto PhysicalCpus() -> size_t
{
    static const size_t k_Count = std::max<size_t>(1, ComputePhysicalCpus());
    return k_Count;
}

auto DefaultWorkers(size_t count) -> size_t
{
    if (const auto k_EnvJobs = EnvJobsOverride())
    {
        return std::max<size_t>(1, std::min(*k_EnvJobs, count));
    }
    const size_t k_Budget = std::clamp<size_t>(std::min(PhysicalCpus(), HeadroomBudget()), 1, 10);
    return std::max<size_t>(1, std::min(k_Budget, count));
}

auto DefaultCodegenWorkers(size_t count, int optLevel, size_t explicitJobs) -> size_t
{
    if (explicitJobs > 0)
    {
        return std::max<size_t>(1, std::min(explicitJobs, count));
    }
    if (const auto k_EnvJobs = EnvJobsOverride())
    {
        return std::max<size_t>(1, std::min(*k_EnvJobs, count));
    }
    const size_t k_PhysHeadroom = std::min(PhysicalCpus(), HeadroomBudget());
    const size_t k_Cap = optLevel <= 0 ? size_t{10} : k_PhysHeadroom;
    const size_t k_Budget = std::clamp<size_t>(k_PhysHeadroom, 1, k_Cap);
    return std::max<size_t>(1, std::min(k_Budget, count));
}

void SetFrontendJobs(size_t jobs)
{
    FrontendJobsSlot().store(jobs);
}

auto FrontendWorkers(size_t count) -> size_t
{
    size_t jobs = FrontendJobsSlot().load();
    if (const auto k_Forced = TryAgniEnv("FRONTEND_THREADS"); k_Forced && *k_Forced)
    {
        if (const auto k_Parsed = Agni::ParseCount(**k_Forced); k_Parsed && *k_Parsed > 0)
        {
            jobs = *k_Parsed;
        }
    }
    return jobs ? std::max<size_t>(1, std::min(jobs, count)) : DefaultWorkers(count);
}
auto HasExplicitJobs() noexcept -> bool
{
    return FrontendJobsSlot().load(std::memory_order_relaxed) > 0;
}

auto ReadBodyWorkerPolicy(std::size_t explicitJobs) -> BodyWorkerPolicy
{
    auto value = TryAgniEnv("PARALLEL_BODIES");
    if (value && *value)
    {
        for (char& c : **value)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (**value == "off" || **value == "0" || **value == "false")
        {
            return {false, explicitJobs};
        }
    }
    return {true, explicitJobs};
}

auto BodyWorkerPolicy::Workers(std::size_t tasks) const -> std::size_t
{
    if (!m_Enabled || tasks <= 1)
    {
        return 1;
    }
    if (m_ExplicitJobs != 0)
    {
        return std::min(m_ExplicitJobs, tasks);
    }
    return std::max<std::size_t>(1, FrontendWorkers(tasks));
}

} // namespace Agni
