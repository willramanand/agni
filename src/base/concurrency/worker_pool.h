#ifndef AGNI_SRC_BASE_CONCURRENCY_WORKER_POOL_H_
#define AGNI_SRC_BASE_CONCURRENCY_WORKER_POOL_H_

#include <cstddef>
#include <exception>
#include <functional>
#include <vector>

namespace crux {

// Worker pools for parallel codegen, hashing, and frontend work (fast-builds
// P1c step 13, D37; perf P1a persistent pools & cross-process jobserver):
// `RunPool` runs tasks on the persistent 8 MiB standard worker pool;
// `RunFrontendPool` runs deep-recursing frontend tasks on the persistent 256
// MiB frontend-stack pool. Both guard re-entrant calls, respect the
// cross-process jobserver, and join the caller's CrashGuard
// (CrashGuard::ThreadScope). Runs task(i) for i = 0 .. count - 1 on up to
// min(workers, count) persistent standard worker threads (8 MiB stack
// reservation, throttled cooperatively by the cross-process jobserver); workers
// <= 1, count <= 1, re-entrant calls inside a pool task, or no thread started
// -> on the calling thread, in order. task returns false when index i failed;
// once an index has failed, no higher index is started, so every index below
// the lowest failure has run. Tasks are non-throwing and report their own
// status/error slots.
void RunPool(std::size_t workers, std::size_t count,
             const std::function<bool(std::size_t)>& task);
// Same contract, executed on the persistent frontend deep-stack pool (256 MiB
// stack reservation and budget, preserving depth_limits() for
// parsing/borrowing/AST walks). Transitional: returns an empty (all-null)
// vector of size `count` until remaining frontend callers drop reading it;
// never catches or throws exceptions.
std::vector<std::exception_ptr> RunFrontendPool(
    std::size_t workers, std::size_t count,
    const std::function<bool(std::size_t)>& task);
// Unthrottled pool execution (bypasses the cross-process jobserver), reserved
// for internal concurrency selftests that must run all threads in parallel even
// on a busy host.
void RunPoolUnthrottled(std::size_t workers, std::size_t count,
                        const std::function<bool(std::size_t)>& task);

}  // namespace crux

#endif  // AGNI_SRC_BASE_CONCURRENCY_WORKER_POOL_H_
