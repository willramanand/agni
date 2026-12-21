#include "Stack.hpp"

#include "base/DepthLimits.hpp"
#include "platform/Environment.hpp"
#include "platform/ProcessTuning.hpp"
#include "platform/InputLimits.hpp"

#include <algorithm>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#endif

namespace Agni
{
namespace
{
// About 8x the worst measured stack cost of one level of each recursion kind across parse,
// check, borrow and lower (clang 23 Debug builds: Windows with the MSVC STL for every kind,
// Linux with libstdc++ for nesting / expression / type; guards disabled, binary search on the crash
// depth; see docs/history.md#fast-builds "Step 1c"). Each kind at its limit uses at most 1/8
// of the stack, so all five kinds at their limits at once (nested inside each other) still use
// under 5/8 of it.
constexpr size_t k_NestingLevelBytes = size_t{192} * 1024;    // if/while: 20.6 KB
constexpr size_t k_ExpressionLevelBytes = size_t{256} * 1024; // binary/unary/call: 28.7 KB
constexpr size_t k_TypeLevelBytes = size_t{64} * 1024;        // T[1], T?, Result<T, E>: 7.6 KB
constexpr size_t k_AliasLevelBytes = size_t{64} * 1024;       // type A1 = A0: 8.5 KB
constexpr size_t k_AggregateLevelBytes = size_t{16} * 1024;   // struct S1 { v: S0; }: 1.9 KB
// Never below the budget every host executable's main thread has.
constexpr size_t k_SmallestFrontendStack = k_MainThreadStackSize;
constexpr size_t k_MaxIdlePoolWorkers = 64;

// Budget of a thread run_on_frontend_stack did not start: main_thread_stack_size, lowered on POSIX
// to the RLIMIT_STACK soft limit the main thread was started with (`ulimit -s 1024` gives a 1 MiB
// main stack; assuming 8 MiB there let a deep source overflow it instead of getting E0002).
// Windows main threads reserve main_thread_stack_size through /STACK (stack-reserve test).
auto CallingThreadStack() noexcept -> size_t
{
#ifdef _WIN32
    return k_MainThreadStackSize;
#else
    static const size_t k_Size = []
    {
        rlimit limit{};
        if (getrlimit(RLIMIT_STACK, &limit) != 0 || limit.rlim_cur == RLIM_INFINITY)
        {
            return k_MainThreadStackSize;
        }
        return std::min(k_MainThreadStackSize, static_cast<size_t>(limit.rlim_cur));
    }();
    return k_Size;
#endif
}
auto StackBudget() noexcept -> size_t&
{
    thread_local size_t budget = CallingThreadStack();
    return budget;
}

auto FrontendStack() -> size_t
{
    static const size_t k_Size =
        std::max(k_SmallestFrontendStack, ReadLoweredLimit("AGNI_INTERNAL_STACK_SIZE", k_FrontendStackSize));
    return k_Size;
}

// Test-only fault injection: AGNI_INTERNAL_STACK_THREAD=fail (exact value) makes starting the
// worker/frontend thread fail, to exercise the calling-thread fallback.
auto ThreadStartFault() -> bool
{
    const auto k_Value = TryEnvironmentValue("AGNI_INTERNAL_STACK_THREAD");
    return k_Value && *k_Value == "fail";
}

#ifdef _WIN32
using Thread = HANDLE;
using ThreadId = DWORD;
auto CurrentThreadId() noexcept -> ThreadId
{
    return GetCurrentThreadId();
}
#else
using Thread = pthread_t;
using ThreadId = pthread_t;
auto CurrentThreadId() noexcept -> ThreadId
{
    return pthread_self();
}
#endif

struct Batch
{
    const std::function<void(size_t)>* m_Body = nullptr;
    std::mutex m_Mutex;
    std::condition_variable m_DoneCv;
    size_t m_Remaining = 0;
};

class PersistentPool;

struct WorkerSlot
{
    PersistentPool* m_Pool = nullptr;
    Thread m_Thread{};
    ThreadId m_ThreadId{};
    size_t m_Budget = k_MainThreadStackSize;
    std::mutex m_Mutex;
    std::condition_variable m_Cv;
    Batch* m_Batch = nullptr;
    size_t m_Index = 0;
    bool m_Stopping = false;
    bool m_Retired = false;
};

void JoinWorkerSlot(const WorkerSlot& slot, ThreadId self) noexcept
{
#ifdef _WIN32
    if (slot.m_Thread != nullptr)
    {
        if (slot.m_ThreadId != self)
        {
            WaitForSingleObject(slot.m_Thread, INFINITE);
        }
        CloseHandle(slot.m_Thread);
    }
#else
    if (pthread_equal(slot.m_ThreadId, self) == 0)
    {
        pthread_join(slot.m_Thread, nullptr);
    }
#endif
}

class PersistentPool
{
public:
    PersistentPool(size_t stackBytesIn, size_t budgetBytesIn) : m_StackBytes(stackBytesIn), m_BudgetBytes(budgetBytesIn)
    {
        m_IdleWorkers.reserve(k_MaxIdlePoolWorkers);
    }

    ~PersistentPool()
    {
        std::vector<std::unique_ptr<WorkerSlot>> owned;
        {
            std::lock_guard const k_Lock(m_Mutex);
            m_ShuttingDown = true;
            m_IdleWorkers.clear();
            owned = std::move(m_AllWorkers);
        }
        for (auto const& slot : owned)
        {
            {
                std::lock_guard const k_Lock(slot->m_Mutex);
                slot->m_Stopping = true;
            }
            slot->m_Cv.notify_one();
        }
        const ThreadId k_Self = CurrentThreadId();
        for (auto const& slot : owned)
        {
            JoinWorkerSlot(*slot, k_Self);
        }
    }

    PersistentPool(const PersistentPool&) = delete;
    auto operator=(const PersistentPool&) -> PersistentPool& = delete;

    // Returns true if the worker should keep looping on idle_workers, false if it should exit.
    auto Recycle(WorkerSlot* slot) -> bool
    {
        std::lock_guard const k_Lock(m_Mutex);
        if (m_ShuttingDown || m_IdleWorkers.size() >= k_MaxIdlePoolWorkers)
        {
            slot->m_Retired = true;
            return false;
        }
        m_IdleWorkers.push_back(slot);
        return true;
    }

    auto Run(size_t count, const std::function<void(size_t)>& body) -> size_t;

private:
    size_t m_StackBytes;
    size_t m_BudgetBytes;
    std::mutex m_Mutex;
    bool m_ShuttingDown = false;
    std::vector<std::unique_ptr<WorkerSlot>> m_AllWorkers;
    std::vector<WorkerSlot*> m_IdleWorkers;
};

void WorkerLoop(WorkerSlot* slot)
{
    uint64_t seenPriorityGen = 0;
    for (;;)
    {
        Batch* batch = nullptr;
        size_t index = 0;
        {
            std::unique_lock lock(slot->m_Mutex);
            slot->m_Cv.wait(lock,
                            [&]
                            {
                                return slot->m_Stopping || slot->m_Batch != nullptr;
                            });
            if (slot->m_Stopping)
            {
                return;
            }
            batch = slot->m_Batch;
            index = slot->m_Index;
            slot->m_Batch = nullptr;
        }
        StackBudget() = slot->m_Budget;
        const uint64_t k_Gen = ProcessPriorityGeneration();
        if (k_Gen != seenPriorityGen)
        {
            TuneWorkerThread();
            seenPriorityGen = k_Gen;
        }
        (*batch->m_Body)(index);
        const bool k_KeepAlive = slot->m_Pool->Recycle(slot);
        {
            std::lock_guard const k_Lock(batch->m_Mutex);
            if (--batch->m_Remaining == 0)
            {
                batch->m_DoneCv.notify_one();
            }
        }
        if (!k_KeepAlive)
        {
            return;
        }
    }
}

#ifdef _WIN32
auto WINAPI ThreadEntry(LPVOID argument) -> DWORD
{
    WorkerLoop(static_cast<WorkerSlot*>(argument));
    return 0;
}
#else
auto ThreadEntry(void* argument) -> void*
{
    WorkerLoop(static_cast<WorkerSlot*>(argument));
    return nullptr;
}
#endif

auto StartWorker(WorkerSlot* slot, size_t stackBytes) -> bool
{
#ifdef _WIN32
    DWORD tid = 0;
    slot->m_Thread = CreateThread(nullptr, stackBytes, ThreadEntry, slot, STACK_SIZE_PARAM_IS_A_RESERVATION, &tid);
    slot->m_ThreadId = tid;
    return slot->m_Thread != nullptr;
#else
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0)
    {
        return false;
    }
    const bool k_Started = pthread_attr_setstacksize(&attributes, stackBytes) == 0 &&
                           pthread_create(&slot->m_Thread, &attributes, ThreadEntry, slot) == 0;
    if (k_Started)
    {
        slot->m_ThreadId = slot->m_Thread;
    }
    pthread_attr_destroy(&attributes);
    return k_Started;
#endif
}

auto PersistentPool::Run(size_t count, const std::function<void(size_t)>& body) -> size_t
{
    if (count == 0 || ThreadStartFault())
    {
        return 0;
    }
    std::vector<WorkerSlot*> picked;
    std::vector<std::unique_ptr<WorkerSlot>> retiredSlots;
    picked.reserve(count);
    {
        std::lock_guard const k_Lock(m_Mutex);
        if (m_ShuttingDown)
        {
            return 0;
        }
        for (auto it = m_AllWorkers.begin(); it != m_AllWorkers.end();)
        {
            if ((*it)->m_Retired)
            {
                retiredSlots.push_back(std::move(*it));
                it = m_AllWorkers.erase(it);
            }
            else
            {
                ++it;
            }
        }
        while (picked.size() < count && !m_IdleWorkers.empty())
        {
            picked.push_back(m_IdleWorkers.back());
            m_IdleWorkers.pop_back();
        }
        while (picked.size() < count)
        {
            m_AllWorkers.reserve(m_AllWorkers.size() + 1);
            auto slot = std::make_unique<WorkerSlot>();
            slot->m_Pool = this;
            slot->m_Budget = m_BudgetBytes;
            if (!StartWorker(slot.get(), m_StackBytes))
            {
                break;
            }
            picked.push_back(slot.get());
            m_AllWorkers.push_back(std::move(slot));
        }
    }
    if (!retiredSlots.empty())
    {
        const ThreadId k_Self = CurrentThreadId();
        for (const auto& slot : retiredSlots)
        {
            JoinWorkerSlot(*slot, k_Self);
        }
    }
    const size_t k_Started = picked.size();
    if (k_Started == 0)
    {
        return 0;
    }
    Batch batch;
    batch.m_Body = &body;
    batch.m_Remaining = k_Started;
    for (size_t i = 0; i < k_Started; ++i)
    {
        WorkerSlot* slot = picked[i];
        {
            std::lock_guard const k_Lock(slot->m_Mutex);
            slot->m_Batch = &batch;
            slot->m_Index = i;
        }
        slot->m_Cv.notify_one();
    }
    {
        std::unique_lock lock(batch.m_Mutex);
        batch.m_DoneCv.wait(lock,
                            [&]
                            {
                                return batch.m_Remaining == 0;
                            });
    }
    return k_Started;
}

auto FrontendPool() -> PersistentPool&
{
    static PersistentPool pool(FrontendStack(), FrontendStack());
    return pool;
}

auto StandardPool() -> PersistentPool&
{
    static PersistentPool pool(k_MainThreadStackSize, CallingThreadStack());
    return pool;
}
} // namespace

auto RunOnFrontendThreads(size_t count, const std::function<void(size_t)>& body) -> size_t
{
    return FrontendPool().Run(count, body);
}

auto RunOnWorkerThreads(size_t count, const std::function<void(size_t)>& body) -> size_t
{
    return StandardPool().Run(count, body);
}

auto RunOnFrontendStack(const std::function<int()>& body) -> int
{
    int result = 1;
    const std::function<void(size_t)> k_Task = [&](size_t)
    {
        result = body();
    };
    if (RunOnFrontendThreads(1, k_Task) == 0)
    {
        // No address space or thread for the big stack (a constrained host): compile on the
        // calling thread instead. Its budget (calling_thread_stack) stays in force, so the
        // depth guards shrink to fit it and deep sources get E0002 rather than a crash.
        return body();
    }
    return result;
}
auto CurrentStackBudget() -> size_t
{
    return StackBudget();
}
auto GetDepthLimits() -> DepthLimits
{
    const size_t k_Budget = StackBudget();
    return {k_Budget / k_NestingLevelBytes, k_Budget / k_ExpressionLevelBytes, k_Budget / k_TypeLevelBytes,
            k_Budget / k_AliasLevelBytes, k_Budget / k_AggregateLevelBytes};
}
} // namespace Agni
