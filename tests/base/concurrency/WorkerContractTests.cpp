#include <atomic>
#include <cstddef>
#include <cstdio>
#include <string_view>
#include <thread>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "platform/Crash.hpp"
#include "platform/FaultLine.hpp"
#include "stack.hpp"

namespace {
bool NestedTasks(bool fallback) {
  const auto caller = std::this_thread::get_id();
  std::atomic<int> completed = 0;
  (void)Agni::RunFrontendPool(2, 4, [&](std::size_t) {
    const auto thread = std::this_thread::get_id();
    if ((thread == caller) != fallback) {
      return false;
    }
    if (!fallback &&
        Agni::current_stack_budget() != Agni::frontend_stack_size) {
      return false;
    }
    std::size_t visits = 0;
    std::size_t failed_index = 5;
    Agni::RunPool(2, 5, [&](std::size_t index) {
      if (thread != std::this_thread::get_id() || index != visits++) {
        return false;
      }
      if (index == 2) {
        failed_index = index;
        return false;
      }
      return true;
    });
    if (visits != 3 || failed_index != 2) {
      return false;
    }
    ++completed;
    return true;
  });
  return completed == 4;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    return 2;
  }
  const std::string_view mode = argv[1];
  if (mode == "body-policy") {
    const auto policy = Agni::ReadBodyWorkerPolicy(8);
    std::printf("%zu %zu %zu\n", policy.Workers(0), policy.Workers(3),
                policy.Workers(20));
    return 0;
  }
  if (mode == "nested" || mode == "fallback") {
    return NestedTasks(mode == "fallback") ? 0 : 1;
  }
  if (mode == "line") {
    Agni::SetFaultLineWidth(130);
    Agni::ClearFaultLine();
    Agni::ClearFaultLine();
    return Agni::FaultReported() ? 0 : 1;
  }
  Agni::CrashEnvelope envelope;
  envelope.crash = "guarded worker\n";
  envelope.fatal_prefix = "reason=\"";
  envelope.fatal_suffix = "\"\n";
  envelope.json = true;
  {
    const Agni::CrashGuard guard(envelope);
    if (mode == "worker") {
      const auto caller = std::this_thread::get_id();
      Agni::RunPoolUnthrottled(2, 2, [&](std::size_t i) {
        if (i == 0 && std::this_thread::get_id() != caller) {
          Agni::RaiseCrashForTest();
        }
        return true;
      });
      return 1;
    }
    if (mode == "guarded") {
      Agni::CrashFatalError("a\nb");
    }
  }
  if (mode == "restored") {
    Agni::CrashFatalError("a\nb");
  }
  return 2;
}
