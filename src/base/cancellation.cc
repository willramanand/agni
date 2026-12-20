#include "base/cancellation.h"

#include <atomic>
#include <functional>
#include <utility>

namespace crux {

namespace {
thread_local const std::atomic<bool>* cancellation = nullptr;
thread_local std::function<void()> poll_observer;
}  // namespace
PollObserver::PollObserver(std::function<void()> observer) {
  poll_observer = std::move(observer);
}
PollObserver::~PollObserver() { poll_observer = nullptr; }
CancellationScope::CancellationScope(const std::atomic<bool>* flag)
    : previous_(std::exchange(cancellation, flag)) {}
CancellationScope::~CancellationScope() { cancellation = previous_; }
bool PollCancellationNonThrowing() {
  if (poll_observer) {
    auto observer = std::move(poll_observer);
    poll_observer = nullptr;
    struct Restore {
      std::function<void()>& observer;
      ~Restore() { poll_observer = std::move(observer); }
    } restore{observer};
    observer();
  }
  return cancellation && cancellation->load(std::memory_order_relaxed);
}
void PollCancellation() {
  if (PollCancellationNonThrowing()) {
    throw AnalysisCancelled{};
  }
}

bool CancellationBound() {
  return cancellation != nullptr || poll_observer != nullptr;
}

}  // namespace crux
