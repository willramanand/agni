#include "platform/process_tuning.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <thread>

#include "platform/environment.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#else
#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <condition_variable>
#include <cstdlib>  // defines __GLIBC__ on glibc (features.h)
#include <exception>
#include <mutex>
#include <system_error>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#endif

namespace crux {
uint64_t NativeProcessId() {
#ifdef _WIN32
  return GetCurrentProcessId();
#else
  return static_cast<uint64_t>(getpid());
#endif
}

#ifdef _WIN32
bool SingleProcessorGroup() { return GetActiveProcessorGroupCount() == 1; }
#endif

namespace {
std::atomic<ProcessPriority> active_priority{ProcessPriority::kNormal};
std::atomic<uint64_t> priority_generation{0};

#if defined(_WIN32)
void ClearEcoqos(void* process) {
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

void ApplyWindowsProcessPriority(void* process, ProcessPriority priority,
                                 bool is_child_tool) {
  if (priority == ProcessPriority::kNormal) {
    // Leave OS default priority class and QoS untouched.
    return;
  }
  const DWORD current = GetPriorityClass(process);
  if (priority == ProcessPriority::kBelowNormal) {
    // Preserve any inherited class lower than Normal; only drop child tools
    // (linker) to BELOW_NORMAL (unless already IDLE), and opt out of EcoQoS so
    // idle P-cores stay usable.
    if (is_child_tool && current != IDLE_PRIORITY_CLASS) {
      SetPriorityClass(process, BELOW_NORMAL_PRIORITY_CLASS);
    }
    ClearEcoqos(process);
    return;
  }
  // ProcessPriority::kHigh: never raise an inherited IDLE/BELOW_NORMAL class up
  // to NORMAL and never lower NORMAL+; explicitly opt out of EcoQoS for
  // dedicated CI/benchmark runs.
  (void)current;
  ClearEcoqos(process);
}
#endif

#if defined(__linux__)
// The helper thread of RunAtProcessPriority. Never destroyed: it stays
// parked in wait() while static destructors run at exit.
struct Spawner {
  std::mutex submit;  // one job at a time
  std::mutex mu;
  std::condition_variable cv;
  const std::function<void()>* job = nullptr;
  bool done = false;
  std::exception_ptr error;
  int nice = 0;  // the helper's own nice: that of the thread that started it
};
std::atomic<Spawner*> spawner{nullptr};

// Called on the thread that applies the priority (main), whose nice
// TuneWorkerThread never raises, so the helper keeps the process's own
// priority.
void StartSpawner() {
  static std::once_flag once;
  std::call_once(once, [] {
    errno = 0;
    const int nice = getpriority(PRIO_PROCESS, 0);
    if (errno != 0) {
      return;
    }
    auto* s = new Spawner;
    s->nice = nice;
    try {
      std::thread([s] {
        std::unique_lock lock(s->mu);
        for (;;) {
          s->cv.wait(lock, [s] { return s->job != nullptr; });
          try {
            (*s->job)();
          } catch (...) {
            s->error = std::current_exception();
          }
          s->job = nullptr;
          s->done = true;
          s->cv.notify_all();
        }
      }).detach();
    } catch (const std::system_error&) {
      delete s;  // no thread: spawns stay on the calling thread
      return;
    }
    spawner.store(s, std::memory_order_release);
  });
}
#endif
}  // namespace

bool ValidProcessPriority(std::string_view value) {
  return ParseProcessPriority(value).has_value();
}

std::optional<ProcessPriority> ParseProcessPriority(std::string_view value) {
  if (value == "below-normal") {
    return ProcessPriority::kBelowNormal;
  }
  if (value == "normal") {
    return ProcessPriority::kNormal;
  }
  if (value == "high") {
    return ProcessPriority::kHigh;
  }
  return std::nullopt;
}

std::string_view ProcessPriorityName(ProcessPriority priority) {
  switch (priority) {
    case ProcessPriority::kBelowNormal:
      return "below-normal";
    case ProcessPriority::kNormal:
      return "normal";
    case ProcessPriority::kHigh:
      return "high";
  }
  return "normal";
}

ProcessPriority ResolveProcessPriority(std::string_view flag_value) {
  if (!flag_value.empty()) {
    if (const auto parsed = ParseProcessPriority(flag_value)) {
      return *parsed;
    }
  }
  if (const auto env = AgniEnv("PRIORITY"); env && !env->empty()) {
    if (const auto parsed = ParseProcessPriority(*env)) {
      return *parsed;
    }
  }
  return std::thread::hardware_concurrency() > 2 ? ProcessPriority::kBelowNormal
                                                 : ProcessPriority::kNormal;
}

void TuneProcess() {
#if defined(__GLIBC__)
  // D-P2.33: glibc grows each thread arena a few pages at a time (mprotect) and
  // trims it again (MADV_DONTNEED); both take the process-wide mmap_lock that
  // every page fault needs, so with many codegen threads the pool serializes on
  // it (1M O2 cold: 1.2 M minor faults, 24 k voluntary switches). A 64 MiB pad
  // (one glibc heap) makes a new arena heap writable at once and keeps it
  // untrimmed: faults 1.2 M -> 30 k, wall 0.87x, RSS +2 %.
  mallopt(M_TOP_PAD, 64 << 20);
#endif
}

void SetProcessPriority(ProcessPriority priority) {
  active_priority.store(priority, std::memory_order_release);
  priority_generation.fetch_add(1, std::memory_order_release);
#if defined(_WIN32)
  ApplyWindowsProcessPriority(GetCurrentProcess(), priority, false);
#elif defined(__linux__)
  if (priority == ProcessPriority::kBelowNormal) {
    StartSpawner();
  }
#else
  (void)priority;
#endif
}

ProcessPriority CurrentProcessPriority() {
  return active_priority.load(std::memory_order_acquire);
}

uint64_t ProcessPriorityGeneration() {
  return priority_generation.load(std::memory_order_acquire);
}

void TuneWorkerThread() {
  const ProcessPriority priority =
      active_priority.load(std::memory_order_acquire);
  if (priority == ProcessPriority::kNormal) {
    return;
  }
#if defined(_WIN32)
  const int level = priority == ProcessPriority::kBelowNormal
                        ? THREAD_PRIORITY_BELOW_NORMAL
                        : THREAD_PRIORITY_NORMAL;
  SetThreadPriority(GetCurrentThread(), level);
#else
  if (priority == ProcessPriority::kBelowNormal) {
    errno = 0;
    const int cur = getpriority(PRIO_PROCESS, 0);
    if (errno != 0 || cur < 10) {
      (void)setpriority(PRIO_PROCESS, 0, 10);
    }
  }
#endif
}

void TuneChild(void* process) {
#if defined(_WIN32)
  if (!process) {
    return;
  }
  ApplyWindowsProcessPriority(
      process, active_priority.load(std::memory_order_acquire), true);
#else
  (void)process;
  if (active_priority.load(std::memory_order_acquire) ==
      ProcessPriority::kBelowNormal) {
    errno = 0;
    const int cur = getpriority(PRIO_PROCESS, 0);
    if (errno == 0 && cur < 10) {
      (void)setpriority(PRIO_PROCESS, 0, 10);
    }
  }
#endif
}

void RunAtProcessPriority(const std::function<void()>& spawn) {
#if defined(__linux__)
  if (Spawner* s = spawner.load(std::memory_order_acquire)) {
    errno = 0;
    const int nice = getpriority(PRIO_PROCESS, 0);  // this thread's
    if (errno == 0 && nice > s->nice) {
      const std::lock_guard<std::mutex> submit(s->submit);
      std::unique_lock lock(s->mu);
      s->done = false;
      s->error = nullptr;
      s->job = &spawn;
      s->cv.notify_all();
      s->cv.wait(lock, [s] { return s->done; });
      if (s->error) {
        std::rethrow_exception(s->error);
      }
      return;
    }
  }
#endif
  spawn();
}

}  // namespace crux
