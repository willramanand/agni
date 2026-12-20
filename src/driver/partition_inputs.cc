#include "driver/partition_inputs.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/concurrency/worker_limits.h"
#include "base/digest.h"
#include "base/hash.h"
#include "cache/cgu_keys.h"
#include "cache/key_file.h"
#include "cache/stdlib_cache.h"
#include "cache/summary_limits.h"
#include "cache/summary_reach.h"
#include "daemon/metadata_cache.h"
#include "daemon/warm_program.h"
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/noop_probe.h"
#include "driver/output_plan.h"
#include "driver/partition_plan.h"
#include "driver/partition_strategy.h"
#include "driver/snapshot_plan.h"
#include "driver/summary_plan.h"
#include "driver/warm_recheck.h"
#include "model/function.h"
#include "model/interface.h"
#include "model/program.h"
#include "model/unit.h"
#include "noop.hpp"
#include "partition/partition.h"
#include "partition/reachability.h"
#include "progress.hpp"
#include "source/source_file.h"

namespace crux {
namespace fs = std::filesystem;
namespace {
ReachabilityOptions ReachOptions(const FileRequest& file_request,
                                 const FilePlan& file_plan,
                                 const Program& program) {
  ReachabilityOptions opts;
  opts.disabled = false;
  opts.is_exec = !file_plan.library;
  opts.library = file_plan.library;
  opts.test_build = file_request.test_build;
  opts.bench_build = file_request.bench_build;
  opts.whole_program = file_plan.optimize && GetO2Cgus() == O2Cgus::kWhole;
  if (file_plan.fuzzer) {
    opts.fuzz_target =
        FuzzTargetFunction(program, file_request.fuzz_target)->link_name;
  }
  return opts;
}

std::expected<void, ReachabilityError> VerifyUnitInputs(
    PartitionInputs& inputs, const FileRequest& file_request, Program& program,
    const NoopProbe& input_probe, const WarmRecheck& warm,
    SummaryPlan& summary_plan, Timings& timings) {
  auto& unit_inputs = inputs.unit_inputs;
  auto& summaries = summary_plan.bodies;
  Digest build_secret;
  if (input_probe.secret_value) {
    build_secret = *input_probe.secret_value;
  } else {
    auto loaded = LoadOrCreateCacheSecret();
    if (!loaded) {
      return std::unexpected(
          ReachabilityError{ReachabilityError::Kind::kInternalError,
                            loaded.error()});
    }
    build_secret = *loaded;
  }
  if (warm.reused && warm.cached && warm.cached->secret == build_secret &&
      warm.cached->unit_inputs.size() == program.units.size()) {
    // Phase 4A + 7A: clean units and interface-unchanged dirty non-root units
    // keep their invariant interface surface hashes & unit_inputs; recompute
    // ONLY dirty units fresh!
    if (warm.cached->interface_surface_hashes.size() == program.units.size()) {
      auto restored = std::make_unique<Program::InterfaceSurfaces>();
      restored->hashes = warm.cached->interface_surface_hashes;
      restored->interface_fingerprints = warm.cached->interface_fingerprints;
      if (warm.root_dirty) {
        restored->hashes[0].clear();
        if (!restored->interface_fingerprints.empty()) {
          restored->interface_fingerprints[0] = {};
        }
      }
      restored->units_by_module = warm.cached->units_by_module;
      program.interface_surfaces = std::move(restored);
    }
    unit_inputs = warm.cached->unit_inputs;
    for (const std::size_t u : warm.dirty_units) {
      if (u < unit_inputs.size()) {
        unit_inputs[u] =
            UnitInputDigest(program, u, &timings.counters.bytes_hashed);
      }
    }
    inputs.summary_reach = warm.cached->cached_summary_reach;
    program.body_summaries = warm.cached->cached_body_summaries.get();
  } else if (summaries) {
    bool stale = false;
    timings.measure("summary_verify", [&] {
      program.interface_surfaces.reset();
      program.deep_interface_hashes.reset();
      // P2 b1: on the pool (-j), one task per unit.
      const std::size_t units = program.units.size();
      auto computed_inputs = UnitInputDigests(
          program,
          file_request.jobs ? std::min(file_request.jobs, units)
                            : DefaultWorkers(units),
          &timings.counters.bytes_hashed);
      if (!computed_inputs) {
        std::rethrow_exception(computed_inputs.error());
      }
      unit_inputs = std::move(*computed_inputs);
      for (std::size_t u = 0; u < units; ++u) {
        if (summaries->Skips(u) &&
            std::string_view(unit_inputs[u]) !=
                std::string_view(reinterpret_cast<const char*>(
                                     summaries->used[u]->input.data()),
                                 kHashSize)) {
          stale = true;
          return;
        }
      }
    });
    if (stale) {
      return std::unexpected(
          ReachabilityError{ReachabilityError::Kind::kSummaryStale, {}});
    }
  }
  return {};
}
std::expected<void, ReachabilityError> LoadReachability(
    PartitionInputs& inputs, const FileRequest& file_request,
    const Program& program, SnapshotPlan& snapshots,
    SummaryPlan& summary_plan) {
  auto& summaries = summary_plan.bodies;
  const auto& request_slot = summary_plan.request_slot;
  const auto& summary_reach_file = inputs.summary_reach_file;
  auto& summary_reach = inputs.summary_reach;
  auto& std_reach = inputs.std_reach;
  if (summaries && summaries->skipped_units > 0) {
    if (const auto links_ok =
            try_check_cache_links(file_request.cache_root, request_slot);
        !links_ok) {
      return std::unexpected(ReachabilityError{
          ReachabilityError::Kind::kInternalError, links_ok.error()});
    }
    std::uint64_t total_source_bytes = 0;
    for (const auto& u : program.units) {
      total_source_bytes += u->source->text.size();
    }
    if (auto cached_reach =
            DaemonLookupSummaryReach(summary_reach_file, summaries->secret)) {
      summary_reach = std::move(*cached_reach);
    } else {
      summary_reach = ReadSummaryReach(summaries->secret, summary_reach_file,
                                       SummarySizeBound(total_source_bytes));
      if (summary_reach) {
        DaemonStoreSummaryReach(summary_reach_file, summaries->secret,
                                *summary_reach);
      }
    }
    if (summaries->std_skipped_units > 0 && snapshots.std_cache &&
        snapshots.std_cache->Enabled()) {
      std_reach = snapshots.std_cache->LoadReach(snapshots.std_ctx_key);
      if (std_reach) {
        if (!summary_reach) {
          summary_reach.emplace();
        }
        std::size_t hydrated_reach = 0;
        for (std::size_t u = 0; u < program.units.size(); ++u) {
          if (!summaries->used_std[u] || u >= summaries->predict.size() ||
              u >= summaries->std_predict.size()) {
            continue;
          }
          const std::string local_key(
              reinterpret_cast<const char*>(summaries->predict[u].data()),
              kHashSize);
          const std::string std_key(
              reinterpret_cast<const char*>(summaries->std_predict[u].data()),
              kHashSize);
          if (!summary_reach->units.contains(local_key)) {
            if (const auto found = std_reach->units.find(std_key);
                found != std_reach->units.end()) {
              summary_reach->units.emplace(local_key, found->second);
              ++hydrated_reach;
            }
          }
        }
        if (file_request.explain_cache && hydrated_reach > 0) {
          const progress::Hold quiet;
          std::cerr << "[cache] stdlib cache hydrated " << hydrated_reach
                    << " stdlib module summaries\n";
        }
      }
    }
    if (summary_reach) {
      for (std::size_t u = 0; u < program.units.size(); ++u) {
        if (!summaries->Skips(u) || u >= summaries->predict.size() ||
            !summaries->used[u]) {
          continue;
        }
        const std::string cur_key(
            reinterpret_cast<const char*>(summaries->predict[u].data()),
            kHashSize);
        if (summary_reach->units.contains(cur_key)) {
          continue;
        }
        const std::string used_key(
            reinterpret_cast<const char*>(summaries->used[u]->predict.data()),
            kHashSize);
        if (const auto found = summary_reach->units.find(used_key);
            found != summary_reach->units.end()) {
          summary_reach->units.emplace(cur_key, found->second);
        }
      }
    }
  }
  return {};
}
}  // namespace

std::expected<Partition, ReachabilityError> PartitionInputs::Prepare(
    const FileRequest& file_request, const FilePlan& file_plan,
    Program& program, const NoopProbe& input_probe, const WarmRecheck& warm,
    SnapshotPlan& snapshots, SummaryPlan& summary_plan, Timings& timings) {
  auto& summaries = summary_plan.bodies;
  std::error_code reach_ec;
  const auto reach_path =
      file_request.cache_root / summary_plan.request_slot / "summaries.reach";
  const auto abs_reach = fs::absolute(reach_path, reach_ec);
  summary_reach_file = reach_ec ? reach_path : abs_reach;
  if (auto verified = VerifyUnitInputs(*this, file_request, program,
                                       input_probe, warm, summary_plan,
                                       timings);
      !verified) {
    return std::unexpected(verified.error());
  }
  if (auto loaded =
          LoadReachability(*this, file_request, program, snapshots, summary_plan);
      !loaded) {
    return std::unexpected(loaded.error());
  }
  // D33: one object per CGU, and under --emit-llvm one `ir/<i>.ll` each (D35).
  auto planned_cgus = timings.measure("partition", [&] {
    return TryPlanPartition(program, file_request.opt_level,
                            ReachOptions(file_request, file_plan, program),
                            summary_reach ? &*summary_reach : nullptr,
                            &timings.counters.borrow_work);
  });
  if (!planned_cgus) {
    return std::unexpected(planned_cgus.error());
  }
  auto cgus = std::move(*planned_cgus);
  timings.counters.instances = cgus.instances.size();         // R4c c4 (D117)
  timings.counters.instances_placed = cgus.instances_placed;  // P2 b7
  timings.counters.instance_verdict_hits = cgus.instance_verdict_hits;
  timings.counters.instance_verdict_misses = cgus.instance_verdict_misses;
  timings.counters.split_surface_cutoffs =
      summaries ? summaries->split_surface_cutoffs : 0;
  timings.counters.split_surface_invalidations =
      summaries ? summaries->split_surface_invalidations : 0;
  timings.counters.summary_view_edges = program.summary_view_edges;

  return cgus;
}
}  // namespace crux
