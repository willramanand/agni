#ifndef AGNI_SRC_MODEL_SUMMARY_STALE_H_
#define AGNI_SRC_MODEL_SUMMARY_STALE_H_

#include <exception>

namespace crux {
// A body was skipped using facts that no longer suffice. Unwind the attempt
// before publishing output, then repeat once with every body available.
struct SummaryStale final : std::exception {
  const char* what() const noexcept override { return "stale module summary"; }
};
}  // namespace crux

#endif  // AGNI_SRC_MODEL_SUMMARY_STALE_H_
