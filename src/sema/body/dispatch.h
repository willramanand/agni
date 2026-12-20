#ifndef AGNI_SRC_SEMA_BODY_DISPATCH_H_
#define AGNI_SRC_SEMA_BODY_DISPATCH_H_

#include <cstddef>
#include <functional>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "diagnostics/Recovery.hpp"
#include "sema/body/instance_request.h"
#include "sema/body/merge.h"
#include "sema/body/result.h"
#include "sema/body/task_plan.h"

namespace Agni {

struct Program;

// L4.10 Part 1: Deterministic per-function BodyResult accumulator and
// thread-pool dispatch harness for parallel body checking (`Phases::bodies()`).
//
// Each body-check worker operates strictly on its own pre-allocated
// `BodyResult` slot, accumulating diagnostics, warnings, local symbol
// allocations, L4.2 effects, L4.4 surface dependencies, and canonical
// instance/poll/check requests without mutating shared `Program` or `Source`
// containers concurrently. After the frontend worker pool joins,
// `MergeBodyResults` commits all outputs in fixed `(unit_index, is_synthesized,
// decl_index)` order so diagnostics, instance deduplication, symbols, and
// effect logs remain byte-identical across `--jobs 1` and
// `--jobs N`.

// Dispatches `tasks` across up to `workers` frontend worker threads
// (`RunFrontendPool`), writing each task into its disjoint pre-allocated
// `BodyResult` slot, rethrowing any non-`Stop` failure in task order, and
// merging deterministically in `(unit_index, is_synthesized, decl_index)`
// order.
template <typename TaskFn>
BodyMergeStats RunParallelBodyChecks(
    Program& program, const std::vector<BodyTaskKey>& keys,
    BodyWorkerPolicy policy, TaskFn&& run_one,
    std::vector<BodyResult>* out_results = nullptr,
    const std::function<void(const BodyResult&,
                             const DeferredInstanceRequest&)>&
        on_unique_instance = {},
    const std::function<void(const BodyResult&)>& on_unit_effects = {}) {
  std::vector<BodyResult> local_results(keys.size());
  for (size_t i = 0; i < keys.size(); ++i) {
    local_results[i].ResetFor(keys[i]);
  }

  const size_t workers = policy.Workers(keys.size());
  RunFrontendPool(workers, keys.size(), [&](size_t idx) -> bool {
    struct BailGuard {
      ThreadBailKind saved = CurrentThreadBail();
      BailGuard() noexcept { ClearThreadBail(); }
      ~BailGuard() { SetThreadBail(saved); }
    } guard;
    run_one(local_results[idx]);
    if (CurrentThreadBail() == ThreadBailKind::kStop ||
        CurrentThreadBail() == ThreadBailKind::kCancelled) {
      local_results[idx].stopped = true;
    }
    return true;
  });

  BodyMergeStats stats = MergeBodyResults(program, local_results,
                                          on_unique_instance, on_unit_effects);
  if (out_results) {
    *out_results = std::move(local_results);
  }
  return stats;
}

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_DISPATCH_H_
