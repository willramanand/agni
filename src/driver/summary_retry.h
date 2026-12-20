#ifndef AGNI_SRC_DRIVER_SUMMARY_RETRY_H_
#define AGNI_SRC_DRIVER_SUMMARY_RETRY_H_

namespace crux {
enum class FileAttempt { kInitial, kWithoutSummaries };

struct FileAttemptOutcome {
  int exit_code = 0;
  bool summary_stale = false;
};

// A new request always starts with its configured cache policy. Only the
// first stale signal triggers a retry. The daemon discards its captured
// output and restores per-request settings after the first attempt returns.
template <typename Compile, typename Reset>
[[nodiscard]] FileAttemptOutcome RunWithSummaryRetry(Compile compile,
                                                     Reset reset) {
  const FileAttemptOutcome first = compile(FileAttempt::kInitial);
  if (!first.summary_stale) {
    return first;
  }
  reset();
  return compile(FileAttempt::kWithoutSummaries);
}
}  // namespace crux

#endif  // AGNI_SRC_DRIVER_SUMMARY_RETRY_H_
