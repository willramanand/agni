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
      crux::PollCancellation();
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
      crux::PollCancellation();
    });
    for (int i = 1; i <= 2; ++i) {
      try {
        crux::PollCancellation();
        return 3;
      } catch (const crux::AnalysisCancelled&) {
        if (calls != i) {
          return 4;
        }
      }
    }
  }
  return crux::CancellationBound() ? 5 : 0;
}
