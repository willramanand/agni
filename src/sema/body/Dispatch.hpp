#pragma once

#include <cstddef>
#include <functional>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "diagnostics/Recovery.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/body/Merge.hpp"
#include "sema/body/Result.hpp"
#include "sema/body/TaskPlan.hpp"

namespace Agni
{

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
// (`RunPoolEx`), writing each task into its disjoint pre-allocated
// `BodyResult` slot, rethrowing any non-`Stop` failure in task order, and
// merging deterministically in `(unit_index, is_synthesized, decl_index)`
// order.
template <typename TaskFn>
auto RunParallelBodyChecks(
    Program& program, const std::vector<BodyTaskKey>& keys, BodyWorkerPolicy policy, TaskFn&& runOne,
    std::vector<BodyResult>* outResults = nullptr,
    const std::function<void(const BodyResult&, const DeferredInstanceRequest&)>& onUniqueInstance = {},
    const std::function<void(const BodyResult&)>& onUnitEffects = {}) -> BodyMergeStats
{
    std::vector<BodyResult> localResults(keys.size());
    for (size_t i = 0; i < keys.size(); ++i)
    {
        localResults[i].ResetFor(keys[i]);
    }

    const size_t k_Workers = policy.Workers(keys.size());
    RunPoolEx(k_Workers, keys.size(),
              PoolRunOptions{"bodies", ResourceClass::FrontendBody, true, false, 1, 32, true, nullptr},
              [&](size_t idx) -> bool
              {
                  struct BailGuard
                  {
                      ThreadBailKind m_Saved = CurrentThreadBail();
                      BailGuard() noexcept
                      {
                          ClearThreadBail();
                      }
                      ~BailGuard()
                      {
                          SetThreadBail(m_Saved);
                      }
                  };
                  const BailGuard k_Guard;
                  runOne(localResults[idx]);
                  const ThreadBailKind k_Bail = CurrentThreadBail();
                  if (k_Bail == ThreadBailKind::Stop || k_Bail == ThreadBailKind::Cancelled)
                  {
                      localResults[idx].m_Stopped = true;
                  }
                  return k_Bail != ThreadBailKind::Cancelled;
              });

    BodyMergeStats stats = MergeBodyResults(program, localResults, onUniqueInstance, onUnitEffects);
    if (outResults)
    {
        *outResults = std::move(localResults);
    }
    return stats;
}

} // namespace Agni
