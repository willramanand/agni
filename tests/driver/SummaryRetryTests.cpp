#include "driver/SummaryRetry.hpp"

#include <stdexcept>

auto main() -> int
{
    using Agni::FileAttempt;
    using Agni::FileAttemptOutcome;
    int attempts = 0;
    int resets = 0;
    const auto k_Reset = [&]
    {
        ++resets;
    };
    const auto k_Stale = [&](FileAttempt attempt) -> FileAttemptOutcome
    {
        ++attempts;
        if (attempt == FileAttempt::Initial)
        {
            return {0, true};
        }
        return {resets == 1 ? 19 : 1, false};
    };
    const auto k_First = Agni::RunWithSummaryRetry(k_Stale, k_Reset);
    if (k_First.m_SummaryStale || k_First.m_ExitCode != 19 || attempts != 2 || resets != 1)
    {
        return 1;
    }

    // The next invocation must see its own cache policy, even on the same worker.
    const auto k_Next = [](FileAttempt attempt) -> FileAttemptOutcome
    {
        return {attempt == FileAttempt::Initial ? 37 : 1, false};
    };
    const auto k_Second = Agni::RunWithSummaryRetry(k_Next, k_Reset);
    if (k_Second.m_SummaryStale || k_Second.m_ExitCode != 37 || resets != 1)
    {
        return 2;
    }

    const auto k_Repeat = [&](FileAttempt) -> FileAttemptOutcome
    {
        ++attempts;
        return {0, true};
    };
    const auto k_Repeated = Agni::RunWithSummaryRetry(k_Repeat, k_Reset);
    if (!k_Repeated.m_SummaryStale || attempts != 4 || resets != 2)
    {
        return 3;
    }

#if defined(__cpp_exceptions)
    const auto k_Error = [](FileAttempt) -> FileAttemptOutcome
    {
        throw std::runtime_error("error");
    };
    try
    {
        (void)Agni::RunWithSummaryRetry(k_Error, k_Reset);
        return 5;
    }
    catch (const std::runtime_error&)
    {
        if (resets != 2)
        {
            return 6;
        }
    }
#endif
    return 0;
}
