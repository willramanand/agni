#include "driver/PartitionInputs.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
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

#include "base/concurrency/WorkerLimits.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/CguKeys.hpp"
#include "cache/KeyFile.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/SummaryLimits.hpp"
#include "cache/SummaryReach.hpp"
#include "daemon/MetadataCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/OutputPlan.hpp"
#include "driver/PartitionPlan.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/SnapshotPlan.hpp"
#include "driver/SummaryPlan.hpp"
#include "driver/WarmRecheck.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "noop.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace fs = std::filesystem;
namespace {
ReachabilityOptions ReachOptions(const FileRequest& file_request,
                                 const FilePlan& file_plan,
                                 const Program& program) {
  ReachabilityOptions opts;
  opts.m_Disabled = false;
  opts.m_IsExec = !file_plan.library;
  opts.m_Library = file_plan.library;
  opts.m_TestBuild = file_request.test_build;
  opts.m_BenchBuild = file_request.bench_build;
  opts.m_WholeProgram = file_plan.optimize && GetO2Cgus() == O2Cgus::kWhole;
  if (file_plan.fuzzer) {
    opts.m_FuzzTarget =
        FuzzTargetFunction(program, file_request.fuzz_target)->m_LinkName;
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
          ReachabilityError{ReachabilityError::Kind::InternalError,
                            loaded.error()});
    }
    build_secret = *loaded;
  }
  if (warm.reused && warm.cached && warm.cached->m_Secret == build_secret &&
      warm.cached->m_UnitInputs.size() == program.m_Units.size()) {
    // Phase 4A + 7A: clean units and interface-unchanged dirty non-root units
    // keep their invariant interface surface hashes & unit_inputs; recompute
    // ONLY dirty units fresh!
    if (warm.cached->m_InterfaceSurfaceHashes.size() == program.m_Units.size()) {
      auto restored = std::make_unique<Program::InterfaceSurfaces>();
      restored->m_Hashes = warm.cached->m_InterfaceSurfaceHashes;
      restored->m_InterfaceFingerprints = warm.cached->m_InterfaceFingerprints;
      if (warm.root_dirty) {
        restored->m_Hashes[0].clear();
        if (!restored->m_InterfaceFingerprints.empty()) {
          restored->m_InterfaceFingerprints[0] = {};
        }
      }
      restored->m_UnitsByModule = warm.cached->m_UnitsByModule;
      program.m_InterfaceSurfaces = std::move(restored);
    }
    unit_inputs = warm.cached->m_UnitInputs;
    for (const std::size_t u : warm.dirty_units) {
      if (u < unit_inputs.size()) {
        unit_inputs[u] =
            UnitInputDigest(program, u, &timings.counters.bytes_hashed);
      }
    }
    inputs.summary_reach = warm.cached->m_CachedSummaryReach;
    program.m_BodySummaries = warm.cached->m_CachedBodySummaries.get();
  } else if (summaries) {
    bool stale = false;
    timings.measure("summary_verify", [&] {
      program.m_InterfaceSurfaces.reset();
      program.m_DeepInterfaceHashes.reset();
      // P2 b1: on the pool (-j), one task per unit.
      const std::size_t units = program.m_Units.size();
      unit_inputs = UnitInputDigests(
          program,
          file_request.jobs ? std::min(file_request.jobs, units)
                            : DefaultWorkers(units),
          &timings.counters.bytes_hashed);
      for (std::size_t u = 0; u < units; ++u) {
        if (summaries->Skips(u) &&
            std::string_view(unit_inputs[u]) !=
                std::string_view(reinterpret_cast<const char*>(
                                     summaries->m_Used[u]->m_Input.data()),
                                 k_HashSize)) {
          stale = true;
          return;
        }
      }
    });
    if (stale) {
      return std::unexpected(
          ReachabilityError{ReachabilityError::Kind::SummaryStale, {}});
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
  if (summaries && summaries->m_SkippedUnits > 0) {
    if (const auto links_ok =
            try_check_cache_links(file_request.cache_root, request_slot);
        !links_ok) {
      return std::unexpected(ReachabilityError{
          ReachabilityError::Kind::InternalError, links_ok.error()});
    }
    std::uint64_t total_source_bytes = 0;
    for (const auto& u : program.m_Units) {
      total_source_bytes += u->m_Source->m_Text.size();
    }
    if (auto cached_reach =
            DaemonLookupSummaryReach(summary_reach_file, summaries->m_Secret)) {
      summary_reach = std::move(*cached_reach);
    } else {
      summary_reach = ReadSummaryReach(summaries->m_Secret, summary_reach_file,
                                       SummarySizeBound(total_source_bytes));
      if (summary_reach) {
        DaemonStoreSummaryReach(summary_reach_file, summaries->m_Secret,
                                *summary_reach);
      }
    }
    if (summaries->m_StdSkippedUnits > 0 && snapshots.std_cache &&
        snapshots.std_cache->Enabled()) {
      std_reach = snapshots.std_cache->LoadReach(snapshots.std_ctx_key);
      if (std_reach) {
        if (!summary_reach) {
          summary_reach.emplace();
        }
        std::size_t hydrated_reach = 0;
        for (std::size_t u = 0; u < program.m_Units.size(); ++u) {
          if (!summaries->m_UsedStd[u] || u >= summaries->m_Predict.size() ||
              u >= summaries->m_StdPredict.size()) {
            continue;
          }
          const std::string local_key(
              reinterpret_cast<const char*>(summaries->m_Predict[u].data()),
              k_HashSize);
          const std::string std_key(
              reinterpret_cast<const char*>(summaries->m_StdPredict[u].data()),
              k_HashSize);
          if (!summary_reach->m_Units.contains(local_key)) {
            if (const auto found = std_reach->m_Units.find(std_key);
                found != std_reach->m_Units.end()) {
              summary_reach->m_Units.emplace(local_key, found->second);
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
      for (std::size_t u = 0; u < program.m_Units.size(); ++u) {
        if (!summaries->Skips(u) || u >= summaries->m_Predict.size() ||
            !summaries->m_Used[u]) {
          continue;
        }
        const std::string cur_key(
            reinterpret_cast<const char*>(summaries->m_Predict[u].data()),
            k_HashSize);
        if (summary_reach->m_Units.contains(cur_key)) {
          continue;
        }
        const std::string used_key(
            reinterpret_cast<const char*>(summaries->m_Used[u]->m_Predict.data()),
            k_HashSize);
        if (const auto found = summary_reach->m_Units.find(used_key);
            found != summary_reach->m_Units.end()) {
          summary_reach->m_Units.emplace(cur_key, found->second);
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
  timings.counters.instances = cgus.m_Instances.size();         // R4c c4 (D117)
  timings.counters.instances_placed = cgus.m_InstancesPlaced;  // P2 b7
  timings.counters.instance_verdict_hits = cgus.m_InstanceVerdictHits;
  timings.counters.instance_verdict_misses = cgus.m_InstanceVerdictMisses;
  timings.counters.split_surface_cutoffs =
      summaries ? summaries->m_SplitSurfaceCutoffs : 0;
  timings.counters.split_surface_invalidations =
      summaries ? summaries->m_SplitSurfaceInvalidations : 0;
  timings.counters.summary_view_edges = program.m_SummaryViewEdges;

  return cgus;
}
}  // namespace Agni
