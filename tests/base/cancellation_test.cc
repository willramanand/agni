#include "base/cancellation.h"

#include <atomic>
#include <thread>

int main() {
  if (crux::CancellationBound()) {
    return 1;
  }
  const std::atomic<bool> stop{true};
  {
    crux::CancellationScope outer(&stop);
    {
      crux::CancellationScope inner(nullptr);
      if (crux::PollCancellationNonThrowing()) {
        return 6;
      }
    }
    bool bound = true;
    std::thread worker([&bound] { bound = crux::CancellationBound(); });
    worker.join();
    if (bound) {
      return 2;
    }
    int calls = 0;
    crux::PollObserver observer([&calls] {
      ++calls;
      // Polling inside the observer must not recursively run it.
      (void)crux::PollCancellationNonThrowing();
    });
    for (int i = 1; i <= 2; ++i) {
      if (!crux::PollCancellationNonThrowing() || calls != i) {
        return 3;
      }
    }
  }
  return crux::CancellationBound() ? 5 : 0;
}
