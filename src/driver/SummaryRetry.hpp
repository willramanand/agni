#pragma once

namespace Agni
{
enum class FileAttempt
{
    Initial,
    WithoutSummaries
};

struct FileAttemptOutcome
{
    int m_ExitCode = 0;
    bool m_SummaryStale = false;
};

// A new request always starts with its configured cache policy. Only the
// first stale signal triggers a retry. The daemon discards its captured
// output and restores per-request settings after the first attempt returns.
template <typename Compile, typename Reset>
[[nodiscard]]
auto RunWithSummaryRetry(Compile compile, Reset reset) -> FileAttemptOutcome
{
    const FileAttemptOutcome k_First = compile(FileAttempt::Initial);
    if (!k_First.m_SummaryStale)
    {
        return k_First;
    }
    reset();
    return compile(FileAttempt::WithoutSummaries);
}
} // namespace Agni
