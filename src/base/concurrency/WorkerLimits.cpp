#include "base/concurrency/WorkerLimits.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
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
#include <windows.h>  // IWYU pragma: keep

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

namespace Agni {

namespace {
std::atomic<size_t> frontend_jobs{0};
std::optional<size_t> EnvJobsOverride() {
  if (const auto forced = TryAgniEnv("JOBS"); forced && *forced) {
    if (const auto parsed = Agni::ParseCount(**forced); parsed && *parsed > 0) {
      return *parsed;
    }
  }
  return std::nullopt;
}

size_t HeadroomBudget() {
  const size_t avail = AvailableCpus();
  if (avail >= 16) {
    return avail - 4;
  }
  if (avail >= 8) {
    return avail - 2;
  }
  if (avail >= 4) {
    return avail - 1;
  }
  return avail;
}

size_t ComputePhysicalCpus() {
#ifdef _WIN32
  DWORD len = 0;
  if (!GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len) &&
      GetLastError() == ERROR_INSUFFICIENT_BUFFER && len > 0) {
    std::vector<uint8_t> buffer(len);
    if (GetLogicalProcessorInformationEx(
            RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
                buffer.data()),
            &len)) {
      size_t cores = 0;
      size_t offset = 0;
      while (offset < len) {
        const auto* info =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                buffer.data() + offset);
        if (info->Relationship == RelationProcessorCore) {
          ++cores;
        }
        if (info->Size == 0) {
          break;
        }
        offset += info->Size;
      }
      if (cores > 0) {
        return cores;
      }
    }
  }
#elif defined(__linux__)
  std::ifstream in("/proc/cpuinfo");
  if (in) {
    std::set<std::pair<int, int> > cores;
    int phys_id = -1;
    int core_id = -1;
    std::string line;
    auto flush = [&] {
      if (phys_id >= 0 && core_id >= 0) {
        cores.emplace(phys_id, core_id);
      }
      phys_id = -1;
      core_id = -1;
    };
    while (std::getline(in, line)) {
      if (line.empty()) {
        flush();
        continue;
      }
      const auto colon = line.find(':');
      if (colon == std::string::npos) {
        continue;
      }
      std::string_view key(line.data(), colon);
      while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) {
        key.remove_suffix(1);
      }
      std::string_view val(line.data() + colon + 1, line.size() - colon - 1);
      while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
        val.remove_prefix(1);
      }
      if (key == "physical id") {
        if (const auto n = Agni::ParseCount(val)) {
          phys_id = static_cast<int>(*n);
        }
      } else if (key == "core id") {
        if (const auto n = Agni::ParseCount(val)) {
          core_id = static_cast<int>(*n);
        }
      }
    }
    flush();
    if (!cores.empty()) {
      return cores.size();
    }
  }
#endif
  return AvailableCpus();
}

}  // namespace
size_t AvailableCpus() {
  const size_t hardware =
      std::max<size_t>(1, std::thread::hardware_concurrency());
#ifdef _WIN32
  // One processor group: the process mask is the whole answer. Several groups
  // (> 64 logical CPUs): the mask covers one group only, so the hardware count
  // stands.
  DWORD_PTR process = 0;
  DWORD_PTR system = 0;
  if (GetActiveProcessorGroupCount() == 1 &&
      GetProcessAffinityMask(GetCurrentProcess(), &process, &system) &&
      process != 0) {
    return std::min(
        hardware,
        static_cast<size_t>(std::popcount(static_cast<uint64_t>(process))));
  }
#elif defined(__linux__)
  // taskset / cgroup cpusets; hardware_concurrency (get_nprocs) ignores them.
  // More CPUs than a cpu_set_t holds -> EINVAL -> the hardware count.
  cpu_set_t set;
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof set, &set) == 0) {
    const int allowed = CPU_COUNT(&set);
    if (allowed > 0) {
      return std::min(hardware, static_cast<size_t>(allowed));
    }
  }
#endif
  return hardware;
}

size_t PhysicalCpus() {
  static const size_t kCount = std::max<size_t>(1, ComputePhysicalCpus());
  return kCount;
}

size_t DefaultWorkers(size_t count) {
  if (const auto env_jobs = EnvJobsOverride()) {
    return std::max<size_t>(1, std::min(*env_jobs, count));
  }
  const size_t budget =
      std::clamp<size_t>(std::min(PhysicalCpus(), HeadroomBudget()), 1, 10);
  return std::max<size_t>(1, std::min(budget, count));
}

size_t DefaultCodegenWorkers(size_t count, int opt_level,
                             size_t explicit_jobs) {
  if (explicit_jobs > 0) {
    return std::max<size_t>(1, std::min(explicit_jobs, count));
  }
  if (const auto env_jobs = EnvJobsOverride()) {
    return std::max<size_t>(1, std::min(*env_jobs, count));
  }
  const size_t phys_headroom = std::min(PhysicalCpus(), HeadroomBudget());
  const size_t cap = opt_level <= 0 ? size_t{10} : phys_headroom;
  const size_t budget = std::clamp<size_t>(phys_headroom, 1, cap);
  return std::max<size_t>(1, std::min(budget, count));
}

void SetFrontendJobs(size_t jobs) { frontend_jobs.store(jobs); }

size_t FrontendWorkers(size_t count) {
  size_t jobs = frontend_jobs.load();
  if (const auto forced = TryAgniEnv("FRONTEND_THREADS"); forced && *forced) {
    if (const auto parsed = Agni::ParseCount(**forced); parsed && *parsed > 0) {
      jobs = *parsed;
    }
  }
  return jobs ? std::max<size_t>(1, std::min(jobs, count))
              : DefaultWorkers(count);
}
bool HasExplicitJobs() noexcept {
  return frontend_jobs.load(std::memory_order_relaxed) > 0;
}

BodyWorkerPolicy ReadBodyWorkerPolicy(std::size_t explicit_jobs) {
  auto value = TryAgniEnv("PARALLEL_BODIES");
  if (value && *value) {
    for (char& c : **value) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (**value == "off" || **value == "0" || **value == "false") {
      return {false, explicit_jobs};
    }
  }
  return {true, explicit_jobs};
}

std::size_t BodyWorkerPolicy::Workers(std::size_t tasks) const {
  if (!enabled || tasks <= 1) {
    return 1;
  }
  if (explicit_jobs != 0) {
    return std::min(explicit_jobs, tasks);
  }
  return std::max<std::size_t>(1, FrontendWorkers(tasks));
}

}  // namespace Agni
