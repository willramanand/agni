#include "lowering/api/ErrorTraces.hpp"

#include <atomic>

namespace Agni::Lowering
{

namespace
{
std::atomic<bool> g_ErrorTracesEnabled{false};
} // namespace

auto ErrorTracesEnabled() -> bool
{
    return g_ErrorTracesEnabled.load(std::memory_order_relaxed);
}

ErrorTraceScope::ErrorTraceScope(bool enabled) : m_Previous(ErrorTracesEnabled())
{
    g_ErrorTracesEnabled.store(enabled, std::memory_order_relaxed);
}

ErrorTraceScope::~ErrorTraceScope()
{
    g_ErrorTracesEnabled.store(m_Previous, std::memory_order_relaxed);
}

} // namespace Agni::Lowering
