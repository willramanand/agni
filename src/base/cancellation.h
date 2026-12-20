#ifndef AGNI_SRC_BASE_CANCELLATION_H_
#define AGNI_SRC_BASE_CANCELLATION_H_

#include <atomic>
#include <exception>
#include <functional>

namespace crux {

// Cooperative cancellation of one editor analysis (D212). A
// CancellationScope binds a flag to the calling thread; PollCancellation()
// throws AnalysisCancelled once that flag is set, and
// PollCancellationNonThrowing() returns true instead. Polled at declaration
// boundaries: every recover() call (checker declarations, borrow-checked
// functions), each module step of the loader and the start of an analysis.
// recover() lets it through (it is neither Stop nor Poisoned); a catch of
// std::exception on its way out must rethrow it first. A thread with no bound
// flag (the CLI, codegen workers) never stops.
struct AnalysisCancelled final : std::exception {
  const char* what() const noexcept override { return "analysis cancelled"; }
};
class CancellationScope {
 public:
  explicit CancellationScope(const std::atomic<bool>* flag);
  ~CancellationScope();
  CancellationScope(const CancellationScope&) = delete;
  CancellationScope& operator=(const CancellationScope&) = delete;

 private:
  const std::atomic<bool>* previous_;
};
[[nodiscard]] bool PollCancellationNonThrowing();
void PollCancellation();
// Test-only observer of this thread's polls (the editor's
// AGNI_INTERNAL_ANALYSIS_STALL hold inside a root recheck): while alive it runs
// at the start of every PollCancellation(), itself unbound for the call so it
// may poll in turn. A thread with none pays one null test per poll.
class PollObserver {
 public:
  explicit PollObserver(std::function<void()> observer);
  ~PollObserver();
  PollObserver(const PollObserver&) = delete;
  PollObserver& operator=(const PollObserver&) = delete;
};
bool CancellationBound();

}  // namespace crux

#endif  // AGNI_SRC_BASE_CANCELLATION_H_
