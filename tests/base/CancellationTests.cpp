#include "base/Cancellation.hpp"

#include <atomic>
#include <thread>

auto main() -> int
{
    if (Agni::CancellationBound())
    {
        return 1;
    }
    const std::atomic<bool> k_Stop{true};
    {
        Agni::CancellationScope outer(&k_Stop);
        {
            Agni::CancellationScope inner(nullptr);
            if (Agni::PollCancellationNonThrowing())
            {
                return 6;
            }
        }
        bool bound = true;
        std::thread worker(
            [&bound]
            {
                bound = Agni::CancellationBound();
            });
        worker.join();
        if (bound)
        {
            return 2;
        }
        int calls = 0;
        Agni::PollObserver observer(
            [&calls]
            {
                ++calls;
                // Polling inside the observer must not recursively run it.
                (void)Agni::PollCancellationNonThrowing();
            });
        for (int i = 1; i <= 2; ++i)
        {
            if (!Agni::PollCancellationNonThrowing() || calls != i)
            {
                return 3;
            }
        }
    }
    return Agni::CancellationBound() ? 5 : 0;
}
