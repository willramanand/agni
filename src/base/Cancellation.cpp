#include "base/Cancellation.hpp"

#include <atomic>
#include <functional>
#include <utility>

namespace Agni
{

namespace
{
thread_local const std::atomic<bool>* g_Cancellation = nullptr;
thread_local std::function<void()> g_PollObserver;
} // namespace
PollObserver::PollObserver(std::function<void()> observer)
{
    g_PollObserver = std::move(observer);
}
PollObserver::~PollObserver()
{
    g_PollObserver = nullptr;
}
CancellationScope::CancellationScope(const std::atomic<bool>* flag) : m_Previous(std::exchange(g_Cancellation, flag))
{
}
CancellationScope::~CancellationScope()
{
    g_Cancellation = m_Previous;
}
auto PollCancellationNonThrowing() -> bool
{
    if (g_PollObserver)
    {
        auto observer = std::move(g_PollObserver);
        g_PollObserver = nullptr;
        struct Restore
        {
            std::function<void()>& m_Observer;
            ~Restore()
            {
                g_PollObserver = std::move(m_Observer);
            }
        } restore{observer};
        observer();
    }
    return g_Cancellation && g_Cancellation->load(std::memory_order_relaxed);
}

auto CancellationBound() -> bool
{
    return g_Cancellation != nullptr || g_PollObserver != nullptr;
}

} // namespace Agni
