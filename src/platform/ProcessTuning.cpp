#include "platform/ProcessTuning.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>

#include "platform/Environment.hpp"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <condition_variable>
#include <cstdlib> // defines __GLIBC__ on glibc (features.h)
#include <mutex>
#if defined(__linux__)
#include <pthread.h>
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#endif

namespace Agni
{
auto NativeProcessId() -> uint64_t
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<uint64_t>(getpid());
#endif
}

#ifdef _WIN32
auto SingleProcessorGroup() -> bool
{
    return GetActiveProcessorGroupCount() == 1;
}
#endif

namespace
{
auto ActivePriorityState() noexcept -> std::atomic<ProcessPriority>&
{
    static constinit std::atomic<ProcessPriority> activePriority{ProcessPriority::Normal};
    return activePriority;
}
auto PriorityGenerationState() noexcept -> std::atomic<uint64_t>&
{
    static constinit std::atomic<uint64_t> generation{0};
    return generation;
}

#if defined(_WIN32)
void ClearEcoqos(void* process)
{
    // D-P2.34: Windows 11 infers EcoQoS for background-launched or below-normal
    // processes on hybrid CPUs (keeping threads on E-cores even when P-cores are
    // idle). Explicitly opt out of execution-speed throttling so idle P-cores
    // remain usable; thread priority controls yielding.
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
}

void ApplyWindowsProcessPriority(void* process, ProcessPriority priority, bool isChildTool)
{
    if (priority == ProcessPriority::Normal)
    {
        // Leave OS default priority class and QoS untouched.
        return;
    }
    const DWORD k_Current = GetPriorityClass(process);
    if (priority == ProcessPriority::BelowNormal)
    {
        // Preserve any inherited class lower than Normal; only drop child tools
        // (linker) to BELOW_NORMAL (unless already IDLE), and opt out of EcoQoS so
        // idle P-cores stay usable.
        if (isChildTool && k_Current != IDLE_PRIORITY_CLASS)
        {
            SetPriorityClass(process, BELOW_NORMAL_PRIORITY_CLASS);
        }
        ClearEcoqos(process);
        return;
    }
    // ProcessPriority::kHigh: never raise an inherited IDLE/BELOW_NORMAL class up
    // to NORMAL and never lower NORMAL+; explicitly opt out of EcoQoS for
    // dedicated CI/benchmark runs.
    (void)k_Current;
    ClearEcoqos(process);
}
#endif

#if defined(__linux__)
// The helper thread of RunAtProcessPriority. Never destroyed: it stays
// parked in wait() while static destructors run at exit.
struct Spawner
{
    std::mutex m_Submit; // one job at a time
    std::mutex m_Mu;
    std::condition_variable m_Cv;
    const std::function<void()>* m_Job = nullptr;
    bool m_Done = false;
    int m_Nice = 0; // the helper's own nice: that of the thread that started it
};
auto SpawnerState() noexcept -> std::atomic<Spawner*>&
{
    static constinit std::atomic<Spawner*> spawner{nullptr};
    return spawner;
}

auto SpawnerThreadMain(void* arg) -> void*
{
    auto* s = static_cast<Spawner*>(arg);
    std::unique_lock lock(s->m_Mu);
    for (;;)
    {
        s->m_Cv.wait(lock,
                     [s]
                     {
                         return s->m_Job != nullptr;
                     });
        (*s->m_Job)();
        s->m_Job = nullptr;
        s->m_Done = true;
        s->m_Cv.notify_all();
    }
}

// Called on the thread that applies the priority (main), whose nice
// TuneWorkerThread never raises, so the helper keeps the process's own
// priority.
void StartSpawner()
{
    static std::once_flag once;
    std::call_once(once,
                   []
                   {
                       errno = 0;
                       const int k_Nice = getpriority(PRIO_PROCESS, 0);
                       if (errno != 0)
                       {
                           return;
                       }
                       auto spawner = std::make_unique<Spawner>();
                       spawner->m_Nice = k_Nice;
                       pthread_t thread{};
                       if (pthread_create(&thread, nullptr, &SpawnerThreadMain, spawner.get()) != 0)
                       {
                           return; // no thread: spawns stay on the calling thread
                       }
                       pthread_detach(thread);
                       SpawnerState().store(spawner.release(), std::memory_order_release);
                   });
}
#endif
} // namespace

auto ValidProcessPriority(std::string_view value) -> bool
{
    return ParseProcessPriority(value).has_value();
}

auto ParseProcessPriority(std::string_view value) -> std::optional<ProcessPriority>
{
    if (value == "below-normal")
    {
        return ProcessPriority::BelowNormal;
    }
    if (value == "normal")
    {
        return ProcessPriority::Normal;
    }
    if (value == "high")
    {
        return ProcessPriority::High;
    }
    return std::nullopt;
}

auto ProcessPriorityName(ProcessPriority priority) -> std::string_view
{
    switch (priority)
    {
    case ProcessPriority::BelowNormal:
        return "below-normal";
    case ProcessPriority::Normal:
        return "normal";
    case ProcessPriority::High:
        return "high";
    }
    return "normal";
}

auto ResolveProcessPriority(std::string_view flagValue) -> ProcessPriority
{
    if (!flagValue.empty())
    {
        if (const auto k_Parsed = ParseProcessPriority(flagValue))
        {
            return *k_Parsed;
        }
    }
    if (const auto k_Env = TryAgniEnv("PRIORITY"); k_Env && *k_Env && !(*k_Env)->empty())
    {
        if (const auto k_Parsed = ParseProcessPriority(**k_Env))
        {
            return *k_Parsed;
        }
    }
    return std::thread::hardware_concurrency() > 2 ? ProcessPriority::BelowNormal : ProcessPriority::Normal;
}

void TuneProcess()
{
#if defined(__GLIBC__)
    // D-P2.33: glibc grows each thread arena a few pages at a time (mprotect) and
    // trims it again (MADV_DONTNEED); both take the process-wide mmap_lock that
    // every page fault needs, so with many codegen threads the pool serializes on
    // it (1M O2 cold: 1.2 M minor faults, 24 k voluntary switches). A 64 MiB pad
    // (one glibc heap) makes a new arena heap writable at once and keeps it
    // untrimmed: faults 1.2 M -> 30 k, wall 0.87x, RSS +2 %.
    mallopt(M_TOP_PAD, static_cast<int>(64U << 20U));
#endif
}

void SetProcessPriority(ProcessPriority priority)
{
    ActivePriorityState().store(priority, std::memory_order_release);
    PriorityGenerationState().fetch_add(1, std::memory_order_release);
#if defined(_WIN32)
    ApplyWindowsProcessPriority(GetCurrentProcess(), priority, false);
#elif defined(__linux__)
    if (priority == ProcessPriority::BelowNormal)
    {
        StartSpawner();
    }
#else
    (void)priority;
#endif
}

auto CurrentProcessPriority() -> ProcessPriority
{
    return ActivePriorityState().load(std::memory_order_acquire);
}

auto ProcessPriorityGeneration() -> uint64_t
{
    return PriorityGenerationState().load(std::memory_order_acquire);
}

void TuneWorkerThread()
{
    const ProcessPriority k_Priority = ActivePriorityState().load(std::memory_order_acquire);
    if (k_Priority == ProcessPriority::Normal)
    {
        return;
    }
#if defined(_WIN32)
    const int k_Level =
        k_Priority == ProcessPriority::BelowNormal ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL;
    SetThreadPriority(GetCurrentThread(), k_Level);
#else
    if (k_Priority == ProcessPriority::BelowNormal)
    {
        errno = 0;
        const int k_Cur = getpriority(PRIO_PROCESS, 0);
        if (errno != 0 || k_Cur < 10)
        {
            (void)setpriority(PRIO_PROCESS, 0, 10);
        }
    }
#endif
}

// NOLINTNEXTLINE(misc-const-correctness) -- Win32 HANDLE requires void*; unused on POSIX.
void TuneChild(void* process)
{
#if defined(_WIN32)
    if (!process)
    {
        return;
    }
    ApplyWindowsProcessPriority(process, ActivePriorityState().load(std::memory_order_acquire), true);
#else
    (void)process;
    if (ActivePriorityState().load(std::memory_order_acquire) == ProcessPriority::BelowNormal)
    {
        errno = 0;
        const int k_Cur = getpriority(PRIO_PROCESS, 0);
        if (errno == 0 && k_Cur < 10)
        {
            (void)setpriority(PRIO_PROCESS, 0, 10);
        }
    }
#endif
}

void RunAtProcessPriority(const std::function<void()>& spawn)
{
#if defined(__linux__)
    if (Spawner* s = SpawnerState().load(std::memory_order_acquire))
    {
        errno = 0;
        const int k_Nice = getpriority(PRIO_PROCESS, 0); // this thread's
        if (errno == 0 && k_Nice > s->m_Nice)
        {
            const std::lock_guard<std::mutex> k_Submit(s->m_Submit);
            std::unique_lock lock(s->m_Mu);
            s->m_Done = false;
            s->m_Job = &spawn;
            s->m_Cv.notify_all();
            s->m_Cv.wait(lock,
                         [s]
                         {
                             return s->m_Done;
                         });
            return;
        }
    }
#endif
    spawn();
}

} // namespace Agni
