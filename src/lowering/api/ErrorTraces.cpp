#include "lowering/api/ErrorTraces.hpp"

#include <atomic>

namespace Agni::Lowering
{

namespace
{
auto ErrorTracesFlag() -> std::atomic<bool>&
{
    static std::atomic<bool> enabled{false};
    return enabled;
}
} // namespace

auto ErrorTracesEnabled() -> bool
{
    return ErrorTracesFlag().load(std::memory_order_relaxed);
}

ErrorTraceScope::ErrorTraceScope(bool enabled) : m_Previous(ErrorTracesEnabled())
{
    ErrorTracesFlag().store(enabled, std::memory_order_relaxed);
}

ErrorTraceScope::~ErrorTraceScope()
{
    ErrorTracesFlag().store(m_Previous, std::memory_order_relaxed);
}

} // namespace Agni::Lowering
