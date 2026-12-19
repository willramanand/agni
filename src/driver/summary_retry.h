#ifndef AGNI_SRC_DRIVER_SUMMARY_RETRY_H_
#define AGNI_SRC_DRIVER_SUMMARY_RETRY_H_

#include "model/summary_stale.h"

namespace crux {
enum class FileAttempt { kInitial, kWithoutSummaries };

// A new request always starts with its configured cache policy. Only the
// first stale signal triggers a retry. The daemon discards its captured
// output and restores per-request settings after the first stack unwinds.
template <typename Compile, typename Reset>
int RunWithSummaryRetry(Compile compile, Reset reset) {
  try {
    return compile(FileAttempt::kInitial);
  } catch (const SummaryStale&) {
    reset();
    return compile(FileAttempt::kWithoutSummaries);
  }
}
}  // namespace crux

#endif  // AGNI_SRC_DRIVER_SUMMARY_RETRY_H_
