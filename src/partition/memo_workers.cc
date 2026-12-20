#include "partition/memo_workers.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "model/arena.h"
#include "model/program.h"
#include "partition/instance_counters.h"
#include "partition/instantiator.h"
#include "partition/partition.h"

namespace crux {

namespace {
bool CloneBody(const MemoBodyJob& job, Partition& result,
               Instantiator& instantiator) {
  auto f = instantiator.CreateMemoShell(*job.tmpl, job.args, job.unit,
                                        job.link_name);
  if (instantiator.Bailed()) {
    return false;
  }
  instantiator.CloneMemoBody(*f, *job.tmpl, job.args, job.unit, job.next_sym);
  if (instantiator.Bailed()) {
    return false;
  }
  result.instances[job.idx] = std::move(f);
  return true;
}
}  // namespace

size_t MemoBodyJobs::RunParallel(Program& program, Partition& result,
                                 Instantiator& instantiator, bool trace) {
  if (parallel.empty()) {
    return 0;
  }
  const size_t max_w = std::max<size_t>(1, PhysicalCpus());
  const size_t by_size = std::max<size_t>(1, parallel.size() / 256);
  const size_t workers = parallel.size() < 256 ? 1 : std::min(max_w, by_size);

  if (workers == 1) {
    for (const auto& job : parallel) {
      if (!CloneBody(job, result, instantiator)) {
        break;
      }
    }
    return workers;
  }

  // Each worker keeps an arena and clone state. Collect exceptions before
  // merging either into the caller's partition.
  std::vector<std::shared_ptr<AstArena>> worker_arenas(workers);
  std::vector<std::unique_ptr<Instantiator>> worker_insts(workers);
  std::vector<uint8_t> needs_serial(parallel.size(), 0);
  std::vector<const char*> bail_why(parallel.size(), nullptr);
  const size_t total_jobs = parallel.size();
  const auto escaped = RunPool(workers, workers, [&](size_t w) {
    const size_t lo = (total_jobs * w) / workers;
    const size_t hi = (total_jobs * (w + 1)) / workers;
    auto arena = std::make_shared<AstArena>();
    AstArenaScope scope(arena.get());
    auto w_inst =
        std::make_unique<Instantiator>(program, result, InstanceCounters{},
                                       Instantiator::Mode::kParallelReplay);
    w_inst->SetHasGenericFrames(instantiator.GetHasGenericFrames());
    for (size_t j = lo; j < hi; ++j) {
      const auto& job = parallel[j];
      if (!CloneBody(job, result, *w_inst)) {
        needs_serial[j] = 1;
        bail_why[j] = w_inst->BailReason();
        w_inst->ResetBail();
      }
    }
    worker_arenas[w] = std::move(arena);
    worker_insts[w] = std::move(w_inst);
    return true;
  });
  for (const auto& error : escaped) {
    if (error) {
      std::fputs("internal error: parallel memo worker failed unexpectedly\n",
                 stderr);
      std::abort();
    }
  }
  for (size_t w = 0; w < workers; ++w) {
    if (worker_arenas[w]) {
      result.retained_arenas.push_back(std::move(worker_arenas[w]));
    }
    if (worker_insts[w]) {
      instantiator.MergeStorage(*worker_insts[w]);
    }
  }
  for (size_t j = 0; j < total_jobs; ++j) {
    if (needs_serial[j]) {
      serial.push_back(std::move(parallel[j]));
    }
  }
  if (trace) {
    std::unordered_map<std::string_view, size_t> why_counts;
    for (size_t j = 0; j < total_jobs; ++j) {
      if (needs_serial[j] && bail_why[j]) {
        ++why_counts[bail_why[j]];
      }
    }
    for (const auto& [rw, rc] : why_counts) {
      std::cerr << "  bail " << rw << "=" << rc << "\n";
    }
  }

  return workers;
}

void MemoBodyJobs::RunSerial(Partition& result,
                             Instantiator& instantiator) const {
  for (const auto& job : serial) {
    if (!CloneBody(job, result, instantiator)) {
      break;
    }
  }
}

}  // namespace crux
