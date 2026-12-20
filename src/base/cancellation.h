#ifndef AGNI_SRC_BASE_CANCELLATION_H_
#define AGNI_SRC_BASE_CANCELLATION_H_

#include <atomic>
#include <functional>

namespace Agni {

// Cooperative cancellation of one editor analysis (D212). A
// CancellationScope binds a flag to the calling thread;
// PollCancellationNonThrowing() returns true once that flag is set. Polled at
// declaration boundaries: every recover call (checker declarations,
// borrow-checked functions), each module step of the loader and the start of
// an analysis. A thread with no bound flag (the CLI, codegen workers) never
// stops.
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

}  // namespace Agni

#endif  // AGNI_SRC_BASE_CANCELLATION_H_
