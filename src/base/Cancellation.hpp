#pragma once

#include <atomic>
#include <functional>

namespace Agni
{

// Cooperative cancellation of one editor analysis (D212). A
// CancellationScope binds a flag to the calling thread;
// PollCancellationNonThrowing() returns true once that flag is set. Polled at
// declaration boundaries: every recover call (checker declarations,
// borrow-checked functions), each module step of the loader and the start of
// an analysis. A thread with no bound flag (the CLI, codegen workers) never
// stops.
class CancellationScope
{
public:
    explicit CancellationScope(const std::atomic<bool>* flag);
    ~CancellationScope();
    CancellationScope(const CancellationScope&) = delete;
    auto operator=(const CancellationScope&) -> CancellationScope& = delete;

private:
    const std::atomic<bool>* m_Previous;
};
[[nodiscard]]
auto PollCancellationNonThrowing() -> bool;
// Test-only observer of this thread's polls (the editor's
// AGNI_INTERNAL_ANALYSIS_STALL hold inside a root recheck): while alive it runs
// at the start of every PollCancellation(), itself unbound for the call so it
// may poll in turn. A thread with none pays one null test per poll.
class PollObserver
{
public:
    explicit PollObserver(std::function<void()> observer);
    ~PollObserver();
    PollObserver(const PollObserver&) = delete;
    auto operator=(const PollObserver&) -> PollObserver& = delete;
};
auto CancellationBound() -> bool;

} // namespace Agni
