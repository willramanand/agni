#include <atomic>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <thread>

#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "platform/crash.h"
#include "platform/fault_line.h"
#include "stack.hpp"

namespace {
bool NestedTasks(bool fallback) {
  const auto caller = std::this_thread::get_id();
  std::atomic<int> completed = 0;
  const auto outer = crux::RunFrontendPool(2, 4, [&](std::size_t) {
    const auto thread = std::this_thread::get_id();
    if ((thread == caller) != fallback) {
      return false;
    }
    if (!fallback &&
        crux::current_stack_budget() != crux::frontend_stack_size) {
      return false;
    }
    std::size_t visits = 0;
    const auto inner = crux::RunPool(2, 5, [&](std::size_t index) {
      if (thread != std::this_thread::get_id() || index != visits++) {
        return false;
      }
      if (index == 2) {
        throw std::logic_error("nested failure");
      }
      return true;
    });
    if (visits != 3 || !inner[2]) {
      return false;
    }
    ++completed;
    return true;
  });
  for (const auto& error : outer) {
    if (error) {
      return false;
    }
  }
  return completed == 4;
}
}  // namespace

int main(int argc, char** argv) try {
  if (argc != 2) {
    return 2;
  }
  const std::string_view mode = argv[1];
  if (mode == "body-policy") {
    const auto policy = crux::ReadBodyWorkerPolicy(8);
    std::printf("%zu %zu %zu\n", policy.Workers(0), policy.Workers(3),
                policy.Workers(20));
    return 0;
  }
  if (mode == "nested" || mode == "fallback") {
    return NestedTasks(mode == "fallback") ? 0 : 1;
  }
  if (mode == "line") {
    crux::SetFaultLineWidth(130);
    crux::ClearFaultLine();
    crux::ClearFaultLine();
    return crux::FaultReported() ? 0 : 1;
  }
  crux::CrashEnvelope envelope;
  envelope.crash = "guarded worker\n";
  envelope.fatal_prefix = "reason=\"";
  envelope.fatal_suffix = "\"\n";
  envelope.json = true;
  {
    const crux::CrashGuard guard(envelope);
    if (mode == "worker") {
      const auto caller = std::this_thread::get_id();
      crux::RunPoolUnthrottled(2, 2, [&](std::size_t i) {
        if (i == 0 && std::this_thread::get_id() != caller) {
          crux::RaiseCrashForTest();
        }
        return true;
      });
      return 1;
    }
    if (mode == "guarded") {
      crux::CrashFatalError("a\nb");
    }
  }
  if (mode == "restored") {
    crux::CrashFatalError("a\nb");
  }
  return 2;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 3;
}
