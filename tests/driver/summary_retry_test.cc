#include "driver/summary_retry.h"

#include <stdexcept>

#include "model/summary_stale.h"

int main() {
  using crux::FileAttempt;
  int attempts = 0;
  int resets = 0;
  auto reset = [&] { ++resets; };
  auto stale = [&](FileAttempt attempt) {
    ++attempts;
    if (attempt == FileAttempt::kInitial) {
      throw crux::SummaryStale{};
    }
    return resets == 1 ? 19 : 1;
  };
  if (crux::RunWithSummaryRetry(stale, reset) != 19 || attempts != 2 ||
      resets != 1) {
    return 1;
  }

  // The next invocation must see its own cache policy, even on the same worker.
  auto next = [](FileAttempt attempt) {
    return attempt == FileAttempt::kInitial ? 37 : 1;
  };
  if (crux::RunWithSummaryRetry(next, reset) != 37 || resets != 1) {
    return 2;
  }

  auto repeat = [&](FileAttempt) -> int {
    ++attempts;
    throw crux::SummaryStale{};
  };
  try {
    crux::RunWithSummaryRetry(repeat, reset);
    return 3;
  } catch (const crux::SummaryStale&) {
    if (attempts != 4 || resets != 2) {
      return 4;
    }
  }

  auto error = [](FileAttempt) -> int { throw std::runtime_error("error"); };
  try {
    crux::RunWithSummaryRetry(error, reset);
    return 5;
  } catch (const std::runtime_error&) {
    if (resets != 2) {
      return 6;
    }
  }
  return 0;
}
