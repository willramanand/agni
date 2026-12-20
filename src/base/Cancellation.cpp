#include "base/Cancellation.hpp"

#include <atomic>
#include <functional>
#include <utility>

namespace Agni
{

namespace
{
auto CancellationSlot() noexcept -> const std::atomic<bool>*&
{
    thread_local const std::atomic<bool>* cancellation = nullptr;
    return cancellation;
}
auto PollObserverSlot() noexcept -> std::function<void()>&
{
    thread_local std::function<void()> pollObserver;
    return pollObserver;
}
} // namespace
PollObserver::PollObserver(std::function<void()> observer)
{
    PollObserverSlot() = std::move(observer);
}
PollObserver::~PollObserver()
{
    PollObserverSlot() = nullptr;
}
CancellationScope::CancellationScope(const std::atomic<bool>* flag)
    : m_Previous(std::exchange(CancellationSlot(), flag))
{
}
CancellationScope::~CancellationScope()
{
    CancellationSlot() = m_Previous;
}
auto PollCancellationNonThrowing() -> bool
{
    if (auto& pollObserver = PollObserverSlot(); pollObserver)
    {
        auto observer = std::move(pollObserver);
        pollObserver = nullptr;
        struct Restore
        {
            std::function<void()>& m_Observer;
            ~Restore()
            {
                PollObserverSlot() = std::move(m_Observer);
            }
        };
        const Restore k_Restore{observer};
        observer();
    }
    const std::atomic<bool>* cancellation = CancellationSlot();
    return cancellation && cancellation->load(std::memory_order_relaxed);
}

auto CancellationBound() -> bool
{
    return CancellationSlot() != nullptr || PollObserverSlot() != nullptr;
}

} // namespace Agni
