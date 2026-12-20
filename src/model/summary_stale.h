#ifndef AGNI_SRC_MODEL_SUMMARY_STALE_H_
#define AGNI_SRC_MODEL_SUMMARY_STALE_H_

namespace Agni {
// A body was skipped using facts that no longer suffice. Abandon the attempt
// before publishing output, then repeat once with every body available.
struct SummaryStale {};
}  // namespace Agni

#endif  // AGNI_SRC_MODEL_SUMMARY_STALE_H_
