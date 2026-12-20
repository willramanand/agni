#include <atomic>
#include <cstddef>
#include <stdexcept>
#include <string_view>
#include <thread>

#include "base/concurrency/worker_pool.h"
#include "platform/crash.h"
#include "platform/fault_line.h"
#include "stack.hpp"

namespace {
bool NestedTasks(bool fallback) {
  const auto caller = std::this_thread::get_id();
  std::atomic<int> completed = 0;
  const auto outer = crux::run_frontend_pool(2, 4, [&](std::size_t) {
    const auto thread = std::this_thread::get_id();
    if ((thread == caller) != fallback) return false;
    if (!fallback && crux::current_stack_budget() != crux::frontend_stack_size)
      return false;
    std::size_t visits = 0;
    const auto inner = crux::run_pool(2, 5, [&](std::size_t index) {
      if (thread != std::this_thread::get_id() || index != visits++)
        return false;
      if (index == 2) throw std::logic_error("nested failure");
      return true;
    });
    if (visits != 3 || !inner[2]) return false;
    ++completed;
    return true;
  });
  for (const auto& error : outer)
    if (error) return false;
  return completed == 4;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const std::string_view mode = argv[1];
  if (mode == "nested" || mode == "fallback")
    return NestedTasks(mode == "fallback") ? 0 : 1;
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
      crux::run_pool_unthrottled(2, 2, [&](std::size_t i) {
        if (i == 0 && std::this_thread::get_id() != caller)
          crux::raise_crash_for_test();
        return true;
      });
      return 1;
    }
    if (mode == "guarded") crux::crash_fatal_error("a\nb");
  }
  if (mode == "restored") crux::crash_fatal_error("a\nb");
  return 2;
}
