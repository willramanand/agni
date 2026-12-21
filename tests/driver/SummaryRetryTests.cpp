#include "driver/SummaryRetry.hpp"

#include <stdexcept>

int main() {
  using Agni::FileAttempt;
  using Agni::FileAttemptOutcome;
  int attempts = 0;
  int resets = 0;
  auto reset = [&] { ++resets; };
  auto stale = [&](FileAttempt attempt) -> FileAttemptOutcome {
    ++attempts;
    if (attempt == FileAttempt::kInitial) {
      return {0, true};
    }
    return {resets == 1 ? 19 : 1, false};
  };
  const auto first = Agni::RunWithSummaryRetry(stale, reset);
  if (first.summary_stale || first.exit_code != 19 || attempts != 2 ||
      resets != 1) {
    return 1;
  }

  // The next invocation must see its own cache policy, even on the same worker.
  auto next = [](FileAttempt attempt) -> FileAttemptOutcome {
    return {attempt == FileAttempt::kInitial ? 37 : 1, false};
  };
  const auto second = Agni::RunWithSummaryRetry(next, reset);
  if (second.summary_stale || second.exit_code != 37 || resets != 1) {
    return 2;
  }

  auto repeat = [&](FileAttempt) -> FileAttemptOutcome {
    ++attempts;
    return {0, true};
  };
  const auto repeated = Agni::RunWithSummaryRetry(repeat, reset);
  if (!repeated.summary_stale || attempts != 4 || resets != 2) {
    return 3;
  }

  auto error = [](FileAttempt) -> FileAttemptOutcome {
    throw std::runtime_error("error");
  };
  try {
    (void)Agni::RunWithSummaryRetry(error, reset);
    return 5;
  } catch (const std::runtime_error&) {
    if (resets != 2) {
      return 6;
    }
  }
  return 0;
}
