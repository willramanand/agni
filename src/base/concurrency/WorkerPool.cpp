#include "base/concurrency/WorkerPool.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "base/concurrency/Jobserver.hpp"
#include "base/concurrency/SchedulerTrace.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "platform/Crash.hpp"
#include "Stack.hpp"

namespace Agni
{

namespace
{
using TraceClock = std::chrono::steady_clock;

auto InPoolTaskSlot() noexcept -> bool&
{
    thread_local bool inPoolTask = false;
    return inPoolTask;
}

struct PoolTaskGuard
{
    bool m_Previous;
    PoolTaskGuard() : m_Previous(InPoolTaskSlot())
    {
        InPoolTaskSlot() = true;
    }
    ~PoolTaskGuard()
    {
        InPoolTaskSlot() = m_Previous;
    }
};

struct ActiveWorkerGuard
{
    std::atomic<std::size_t>* m_Active = nullptr;
    ActiveWorkerGuard(bool trace, std::atomic<std::size_t>& active, std::atomic<std::size_t>& peak) noexcept
    {
        if (!trace)
        {
            return;
        }
        m_Active = &active;
        const std::size_t k_Now = active.fetch_add(1, std::memory_order_relaxed) + 1;
        std::size_t seen = peak.load(std::memory_order_relaxed);
        while (k_Now > seen && !peak.compare_exchange_weak(seen, k_Now, std::memory_order_relaxed))
        {
        }
    }
    ~ActiveWorkerGuard() noexcept
    {
        if (m_Active != nullptr)
        {
            m_Active->fetch_sub(1, std::memory_order_relaxed);
        }
    }
    ActiveWorkerGuard(const ActiveWorkerGuard&) = delete;
    auto operator=(const ActiveWorkerGuard&) -> ActiveWorkerGuard& = delete;
};

struct SlotLease
{
    Jobserver& m_Server;
    std::optional<std::size_t> m_Slot;
    explicit SlotLease(Jobserver& s) noexcept : m_Server(s)
    {
    }
    ~SlotLease()
    {
        if (m_Slot)
        {
            m_Server.ReleaseOne(*m_Slot);
        }
    }
    SlotLease(const SlotLease&) = delete;
    auto operator=(const SlotLease&) -> SlotLease& = delete;
};

auto ElapsedUs(TraceClock::time_point start, TraceClock::time_point end) noexcept -> std::uint64_t
{
    const auto k_Diff = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
    return k_Diff > 0 ? static_cast<std::uint64_t>(k_Diff) : 0;
}

} // namespace

void RunPoolEx(std::size_t workers, std::size_t count, const PoolRunOptions& options,
               const std::function<bool(std::size_t)>& task)
{
    const bool k_Trace = SchedulerTraceEnabled();
    const TraceClock::time_point k_StageStart = k_Trace ? TraceClock::now() : TraceClock::time_point{};
    const std::size_t k_Requested = std::min(workers, count);

    std::atomic<std::size_t> next{0};
    // Lowest failed index so far (SIZE_MAX: none); only ever lowered.
    std::atomic<std::size_t> lowestFailed{std::numeric_limits<std::size_t>::max()};
    std::atomic<std::size_t> activeWorkers{0};
    std::atomic<std::size_t> peakActiveWorkers{0};
    std::atomic<std::size_t> batchesDispatched{0};
    std::atomic<std::uint64_t> queueWaitUs{0};
    std::atomic<std::uint64_t> workUs{0};
    std::atomic<std::uint64_t> criticalTaskUs{0};
    std::atomic<std::uint64_t> failures{0};
    std::uint64_t localFallbacks = 0;
    std::uint64_t bytesReserved = 0;
    std::size_t admittedWorkers = k_Requested;
    bool microBatched = false;
    std::size_t batchSize = 1;

    const auto k_Fail = [&](std::size_t index)
    {
        std::size_t seen = lowestFailed.load(std::memory_order_acquire);
        while (index < seen &&
               !lowestFailed.compare_exchange_weak(seen, index, std::memory_order_acq_rel, std::memory_order_acquire))
        {
        }
    };
    const auto k_Drain = [&]
    {
        const PoolTaskGuard k_TaskGuard;
        const ActiveWorkerGuard k_ActiveGuard(k_Trace, activeWorkers, peakActiveWorkers);
        for (;;)
        {
            const std::size_t k_Start = next.fetch_add(batchSize, std::memory_order_relaxed);
            // Indexes come in increasing order and lowestFailed only falls, so once
            // past it every later index is too.
            if (k_Start >= count || k_Start > lowestFailed.load(std::memory_order_acquire))
            {
                return;
            }
            const std::size_t k_End = std::min(k_Start + batchSize, count);
            if (k_Trace)
            {
                batchesDispatched.fetch_add(1, std::memory_order_relaxed);
            }
            for (std::size_t idx = k_Start; idx < k_End; ++idx)
            {
                if (idx > lowestFailed.load(std::memory_order_acquire))
                {
                    return;
                }
                const TraceClock::time_point k_TaskStart = k_Trace ? TraceClock::now() : TraceClock::time_point{};
                const bool k_Ok = task(idx);
                if (k_Trace)
                {
                    const std::uint64_t k_TaskUs = ElapsedUs(k_TaskStart, TraceClock::now());
                    workUs.fetch_add(k_TaskUs, std::memory_order_relaxed);
                    std::uint64_t seenCrit = criticalTaskUs.load(std::memory_order_relaxed);
                    while (k_TaskUs > seenCrit &&
                           !criticalTaskUs.compare_exchange_weak(seenCrit, k_TaskUs, std::memory_order_relaxed))
                    {
                    }
                }
                if (!k_Ok)
                {
                    if (k_Trace)
                    {
                        failures.fetch_add(1, std::memory_order_relaxed);
                    }
                    k_Fail(idx);
                    return;
                }
            }
        }
    };
    const auto k_EmitTrace = [&]
    {
        if (!k_Trace)
        {
            return;
        }
        const std::uint64_t k_WallUs = ElapsedUs(k_StageStart, TraceClock::now());
        const std::uint64_t k_TotalWorkUs = workUs.load(std::memory_order_relaxed);
        const std::uint64_t k_CapacityUs = static_cast<std::uint64_t>(admittedWorkers) * k_WallUs;
        const std::uint64_t k_IdleWorkerUs = k_CapacityUs > k_TotalWorkUs ? k_CapacityUs - k_TotalWorkUs : 0;
        RecordStageSchedule(StageScheduleRecord{
            .m_Stage = options.m_Stage != nullptr ? std::string(options.m_Stage) : std::string("pool"),
            .m_ResourceClass = options.m_ResourceClass,
            .m_RequestedWorkers = k_Requested,
            .m_AdmittedWorkers = admittedWorkers,
            .m_PeakActiveWorkers = peakActiveWorkers.load(std::memory_order_relaxed),
            .m_TasksTotal = count,
            .m_BatchesDispatched = batchesDispatched.load(std::memory_order_relaxed),
            .m_QueueWaitUs = queueWaitUs.load(std::memory_order_relaxed),
            .m_WorkUs = k_TotalWorkUs,
            .m_WallUs = k_WallUs,
            .m_IdleWorkerUs = k_IdleWorkerUs,
            .m_CriticalTaskUs = criticalTaskUs.load(std::memory_order_relaxed),
            .m_BytesReserved = bytesReserved,
            .m_LocalFallbacks = localFallbacks,
            .m_Failures = failures.load(std::memory_order_relaxed),
            .m_MicroBatched = microBatched,
        });
    };

    const bool k_Reentrant = InPoolTaskSlot();
    if (k_Requested <= 1 || k_Reentrant)
    {
        admittedWorkers = count == 0 ? 0 : 1;
        if (k_Reentrant && k_Requested > 1)
        {
            localFallbacks = 1;
        }
        if (count > 0)
        {
            k_Drain();
        }
        k_EmitTrace();
        return;
    }

    AdmissionLease admissionLease;
    std::size_t effectiveWorkers = k_Requested;
    if (options.m_Budget != nullptr || CoopAdmissionEnabled())
    {
        AdmissionBudget& budget = options.m_Budget != nullptr ? *options.m_Budget : DefaultAdmissionBudget();
        admissionLease = budget.Acquire(options.m_ResourceClass, k_Requested, count);
        effectiveWorkers = admissionLease.Workers();
        bytesReserved = admissionLease.ReservedBytes();
        admittedWorkers = effectiveWorkers;
        if (effectiveWorkers <= 1)
        {
            if (effectiveWorkers == 0)
            {
                localFallbacks = 1;
            }
            k_Drain();
            k_EmitTrace();
            return;
        }
    }

    if (options.m_AllowMicroBatch && options.m_MaxBatchSize > 1 && MicroBatchEnabled() && effectiveWorkers > 1 &&
        count >= effectiveWorkers * 4)
    {
        const std::size_t k_MinBatch = std::max<std::size_t>(1, options.m_MinBatchSize);
        const std::size_t k_MaxBatch = std::max(k_MinBatch, options.m_MaxBatchSize);
        batchSize = std::clamp(count / (effectiveWorkers * 8), k_MinBatch, k_MaxBatch);
        microBatched = (batchSize > 1);
    }

    const TraceClock::time_point k_DispatchStart = k_Trace ? TraceClock::now() : TraceClock::time_point{};
    Jobserver& server = DefaultJobserver();
    // Respect explicit `-j N` unless AGNI_MAX_GLOBAL_JOBS
    // was explicitly set; internal selftests can also pass bypass_jobserver=true.
    const bool k_ExplicitUserJobs = HasExplicitJobs();
    const bool k_Throttle =
        !options.m_BypassJobserver && server.Enabled() && (!k_ExplicitUserJobs || server.CustomCapacity());
    if (!k_Throttle)
    {
        const std::function<void(std::size_t)> k_Worker = [&](std::size_t)
        {
            const CrashGuard::ThreadScope k_Scope;
            const PoolTaskGuard k_TaskGuard;
            if (k_Trace)
            {
                queueWaitUs.fetch_add(ElapsedUs(k_DispatchStart, TraceClock::now()), std::memory_order_relaxed);
            }
            k_Drain();
        };
        const std::size_t k_Started = options.m_FrontendStack ? RunOnFrontendThreads(effectiveWorkers, k_Worker)
                                                              : RunOnWorkerThreads(effectiveWorkers, k_Worker);
        if (k_Started == 0)
        {
            ++localFallbacks;
            k_Drain();
        }
        k_EmitTrace();
        return;
    }

    // Dynamic per-worker jobserver acquisition with a single-poller waiter queue:
    // worker 0 always runs (implicit forward-progress slot) and tries best-effort
    // slot accounting; among workers 1..effectiveWorkers-1, at most one worker polls
    // `TryAcquireOne()` with exponential backoff (2ms -> 4ms -> 8ms -> 16ms ->
    // 32ms) while all other waiters sleep on `waitCv` at 0% CPU. On acquiring a
    // slot, the poller immediately notifies one sleeping waiter to cascade-claim
    // any remaining free slots or take over polling.
    std::mutex waitMutex;
    std::condition_variable waitCv;
    bool pollerActive = false;
    std::atomic<bool> batchDone{false};
    const auto k_WorkFinished = [&]() noexcept
    {
        if (batchDone.load(std::memory_order_acquire))
        {
            return true;
        }
        const std::size_t k_Cur = next.load(std::memory_order_relaxed);
        const std::size_t k_FailAt = lowestFailed.load(std::memory_order_relaxed);
        return k_Cur >= count || k_Cur > k_FailAt;
    };
    const auto k_FinishNotify = [&]
    {
        {
            const std::lock_guard k_Lock(waitMutex);
            batchDone.store(true, std::memory_order_release);
        }
        waitCv.notify_all();
    };
    // Reserve worker 0's best-effort slot before waking workers 1..effectiveWorkers-1 so
    // extra workers cannot claim all `cap` slots before worker 0 starts (which
    // would let `cap + 1` workers run concurrently in this process). Worker 0
    // takes ownership of the lease and releases it as soon as it finishes
    // draining; if no thread starts (started == 0), the calling thread releases
    // it after the serial fallback.
    SlotLease worker0Lease(server);
    worker0Lease.m_Slot = server.TryAcquireOne();
    const std::function<void(std::size_t)> k_Worker = [&](std::size_t workerIndex)
    {
        const CrashGuard::ThreadScope k_Scope;
        const PoolTaskGuard k_TaskGuard;
        SlotLease lease(server);
        if (workerIndex == 0)
        {
            lease.m_Slot = worker0Lease.m_Slot;
            worker0Lease.m_Slot.reset();
            if (k_Trace)
            {
                queueWaitUs.fetch_add(ElapsedUs(k_DispatchStart, TraceClock::now()), std::memory_order_relaxed);
            }
            k_Drain();
            k_FinishNotify();
            return;
        }
        {
            std::unique_lock lock(waitMutex);
            waitCv.wait(lock,
                        [&]
                        {
                            return k_WorkFinished() || !pollerActive;
                        });
            if (k_WorkFinished())
            {
                return;
            }
            pollerActive = true;
        }
        unsigned waitMs = 2;
        while (!k_WorkFinished())
        {
            lease.m_Slot = server.TryAcquireOne();
            if (lease.m_Slot)
            {
                {
                    const std::lock_guard k_Lock(waitMutex);
                    pollerActive = false;
                }
                waitCv.notify_one();
                if (k_Trace)
                {
                    queueWaitUs.fetch_add(ElapsedUs(k_DispatchStart, TraceClock::now()), std::memory_order_relaxed);
                }
                k_Drain();
                k_FinishNotify();
                return;
            }
            std::unique_lock lock(waitMutex);
            waitCv.wait_for(lock, std::chrono::milliseconds(waitMs),
                            [&]
                            {
                                return k_WorkFinished();
                            });
            waitMs = std::min<unsigned>(waitMs * 2, 32);
        }
        {
            const std::lock_guard k_Lock(waitMutex);
            pollerActive = false;
        }
        waitCv.notify_all();
    };
    const std::size_t k_Started = options.m_FrontendStack ? RunOnFrontendThreads(effectiveWorkers, k_Worker)
                                                          : RunOnWorkerThreads(effectiveWorkers, k_Worker);
    if (k_Started == 0)
    {
        // No thread could start (constrained host, or the stack-thread fault): the
        // calling thread does all the work, still in index order.
        ++localFallbacks;
        k_Drain();
    }
    k_EmitTrace();
}

void RunPool(std::size_t workers, std::size_t count, const std::function<bool(std::size_t)>& task)
{
    RunPoolEx(workers, count, PoolRunOptions{}, task);
}

void RunFrontendPool(std::size_t workers, std::size_t count, const std::function<bool(std::size_t)>& task)
{
    PoolRunOptions options;
    options.m_FrontendStack = true;
    RunPoolEx(workers, count, options, task);
}

void RunPoolUnthrottled(std::size_t workers, std::size_t count, const std::function<bool(std::size_t)>& task)
{
    PoolRunOptions options;
    options.m_BypassJobserver = true;
    RunPoolEx(workers, count, options, task);
}

} // namespace Agni
