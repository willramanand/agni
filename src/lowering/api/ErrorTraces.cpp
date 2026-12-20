#include "lowering/api/ErrorTraces.hpp"

#include <atomic>

namespace Agni::Lowering {

namespace {
std::atomic<bool> error_traces_enabled{false};
}  // namespace

bool ErrorTracesEnabled() {
  return error_traces_enabled.load(std::memory_order_relaxed);
}

ErrorTraceScope::ErrorTraceScope(bool enabled)
    : previous_(ErrorTracesEnabled()) {
  error_traces_enabled.store(enabled, std::memory_order_relaxed);
}

ErrorTraceScope::~ErrorTraceScope() {
  error_traces_enabled.store(previous_, std::memory_order_relaxed);
}

}  // namespace Agni::Lowering
