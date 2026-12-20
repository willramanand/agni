#include "base/concurrency/WorkerPool.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

#include "base/concurrency/Jobserver.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "platform/Crash.hpp"
#include "stack.hpp"

namespace Agni
{

namespace
{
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
struct SlotLease
{
    Jobserver& m_Server;
    std::optional<size_t> m_Slot;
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

void RunPoolImpl(bool frontendStack, bool bypassJobserver, size_t workers, size_t count,
                 const std::function<bool(size_t)>& task)
{
    std::atomic<size_t> next{0};
    // Lowest failed index so far (SIZE_MAX: none); only ever lowered.
    std::atomic<size_t> lowestFailed{SIZE_MAX};
    const auto k_Fail = [&](size_t index)
    {
        size_t seen = lowestFailed.load();
        while (index < seen && !lowestFailed.compare_exchange_weak(seen, index))
        {
        }
    };
    const auto k_Drain = [&]
    {
        for (;;)
        {
            const size_t k_Index = next.fetch_add(1);
            // Indexes come in increasing order and lowest_failed only falls, so once
            // past it every later index is too.
            if (k_Index >= count || k_Index > lowestFailed.load())
            {
                return;
            }
            if (!task(k_Index))
            {
                k_Fail(k_Index);
            }
        }
    };
    const size_t k_Requested = std::min(workers, count);
    if (k_Requested <= 1 || InPoolTaskSlot())
    {
        k_Drain();
        return;
    }
    Jobserver& server = DefaultJobserver();
    // Respect explicit `-j N` unless AGNI_MAX_GLOBAL_JOBS / CRUX_MAX_GLOBAL_JOBS
    // was explicitly set; internal selftests can also pass bypass_jobserver=true.
    const bool k_ExplicitUserJobs = HasExplicitJobs();
    const bool k_Throttle = !bypassJobserver && server.Enabled() && (!k_ExplicitUserJobs || server.CustomCapacity());
    if (!k_Throttle)
    {
        const std::function<void(size_t)> k_Worker = [&](size_t)
        {
            const CrashGuard::ThreadScope k_Scope;
            const PoolTaskGuard k_TaskGuard;
            k_Drain();
        };
        const size_t k_Started = frontendStack ? run_on_frontend_threads(k_Requested, k_Worker)
                                               : run_on_worker_threads(k_Requested, k_Worker);
        if (k_Started == 0)
        {
            k_Drain();
        }
        return;
    }

    // Dynamic per-worker jobserver acquisition with a single-poller waiter queue:
    // worker 0 always runs (implicit forward-progress slot) and tries best-effort
    // slot accounting; among workers 1..requested-1, at most one worker polls
    // `TryAcquireOne()` with exponential backoff (2ms -> 4ms -> 8ms -> 16ms ->
    // 32ms) while all other waiters sleep on `wait_cv` at 0% CPU. On acquiring a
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
        const size_t k_Cur = next.load(std::memory_order_relaxed);
        const size_t k_FailAt = lowestFailed.load(std::memory_order_relaxed);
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
    // Reserve worker 0's best-effort slot before waking workers 1..requested-1 so
    // extra workers cannot claim all `cap` slots before worker 0 starts (which
    // would let `cap + 1` workers run concurrently in this process). Worker 0
    // takes ownership of the lease and releases it as soon as it finishes
    // draining; if no thread starts (started == 0), the calling thread releases
    // it after the serial fallback.
    SlotLease worker0Lease(server);
    worker0Lease.m_Slot = server.TryAcquireOne();
    const std::function<void(size_t)> k_Worker = [&](size_t workerIndex)
    {
        const CrashGuard::ThreadScope k_Scope;
        const PoolTaskGuard k_TaskGuard;
        SlotLease lease(server);
        if (workerIndex == 0)
        {
            lease.m_Slot = worker0Lease.m_Slot;
            worker0Lease.m_Slot.reset();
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
    const size_t k_Started =
        frontendStack ? run_on_frontend_threads(k_Requested, k_Worker) : run_on_worker_threads(k_Requested, k_Worker);
    if (k_Started == 0)
    {
        // No thread could start (constrained host, or the stack-thread fault): the
        // calling thread does all the work, still in index order.
        k_Drain();
    }
}

} // namespace
void RunPool(size_t workers, size_t count, const std::function<bool(size_t)>& task)
{
    RunPoolImpl(false, false, workers, count, task);
}

void RunFrontendPool(size_t workers, size_t count, const std::function<bool(size_t)>& task)
{
    RunPoolImpl(true, false, workers, count, task);
}

void RunPoolUnthrottled(size_t workers, size_t count, const std::function<bool(size_t)>& task)
{
    RunPoolImpl(false, true, workers, count, task);
}

} // namespace Agni
