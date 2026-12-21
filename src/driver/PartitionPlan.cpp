#include "driver/PartitionPlan.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <ratio>
#include <string>
#include <system_error>
#include <utility>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/KeyFile.hpp"
#include "cache/PartitionMemo.hpp"
#include "driver/InstanceVerdict.hpp"
#include "driver/PartitionStrategy.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/CodegenUnits.hpp"
#include "partition/InstanceCounters.hpp"
#include "partition/InstanceMemo.hpp"
#include "partition/InstancePlan.hpp"
#include "partition/Memo.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"
#include "work_counts.hpp"

namespace Agni {

Partition PlanPartition(Program& program, int opt_level) {
  return PlanPartition(program, opt_level, ReachabilityOptions{});
}

Partition PlanPartition(Program& program, int opt_level,
                        const ReachabilityOptions& reach_opts,
                        const SummaryReachMap* summary_reach,
                        uint64_t* borrow_work) {
  auto planned = TryPlanPartition(program, opt_level, reach_opts, summary_reach,
                                  borrow_work);
  if (!planned) {
    const char* msg =
        planned.error().m_Kind == ReachabilityError::Kind::SummaryStale
            ? "stale module summary"
            : planned.error().m_Message.c_str();
    std::fprintf(stderr, "internal error: %s\n", msg);
    std::fflush(stderr);
    std::abort();
  }
  return std::move(*planned);
}

std::expected<Partition, ReachabilityError> TryPlanPartition(
    Program& program, int opt_level, const ReachabilityOptions& reach_opts,
    const SummaryReachMap* summary_reach, uint64_t* borrow_work) {
  namespace fs = std::filesystem;
  const auto counters =
      active_work ? InstanceCounters{&active_work->user, &active_work->standard}
                  : InstanceCounters{};
  const bool optimize = opt_level > 0;
  const bool whole_program = optimize && GetO2Cgus() == O2Cgus::kWhole;
  const bool cross_unit = opt_level >= 2 && GetO2Cgus() == O2Cgus::kModule;
  const auto strategy = whole_program ? PartitionStrategy::WholeProgram
                        : cross_unit  ? PartitionStrategy::CrossUnit
                                      : PartitionStrategy::PerUnit;
  Partition result;
  const auto placement =
      whole_program ? InstancePlacement::Copies : GetInstancePlacement();
  InitializePartition(program, result, strategy, placement);

  const auto has_unit_error = [&] {
    return !program.m_Units.empty() && program.m_Units[0]->m_Source &&
           !program.m_Units[0]->m_Source->m_Diagnostics.empty();
  };
  const bool pruning = ReachabilityEnabled(reach_opts);
  const bool use_memo =
      !whole_program && pruning && PartitionMemoEnabled() &&
      (!program.m_BodySummaries || program.m_BodySummaries->m_Read) &&
      !InstanceRecheckForced() && !program.m_Units.empty();
  const auto trace_memo_env =
      TryEnvironmentValue("AGNI_INTERNAL_TRACE_PARTITION_MEMO");
  const bool trace_memo = trace_memo_env && *trace_memo_env == "1";
  std::optional<fs::path> memo_dir;
  std::optional<Digest> memo_secret;
  if (use_memo) {
    memo_dir = PartitionMemoDirectory();
    if (memo_dir) {
      const auto t0 = std::chrono::steady_clock::now();
      if (program.m_BodySummaries) {
        memo_secret = program.m_BodySummaries->m_Secret;
      } else {
        auto loaded = LoadOrCreateCacheSecret();
        if (loaded) {
          memo_secret = *loaded;
        } else if (trace_memo) {
          std::cerr << "[partition-memo] invalid_or_tampered\n";
        }
      }
      if (memo_secret) {
        const Digest slot_key = ComputePartitionSlotKey(*memo_secret, program,
                                                        opt_level, reach_opts);
        const fs::path memo_file = *memo_dir / (ToHex(slot_key) + ".pmem");
        const auto candidate =
            ReadPartitionMemo(*memo_secret, memo_file,
                              PartitionMemoSizeBound(program.m_Units.size()));
        const auto t1 = std::chrono::steady_clock::now();
        if (!candidate) {
          if (trace_memo) {
            std::error_code ec;
            const bool existed = fs::exists(memo_file, ec) && !ec;
            std::cerr << (existed ? "[partition-memo] invalid_or_tampered\n"
                                  : "[partition-memo] miss\n");
          }
        } else {
          const auto key_info =
              ComputePartitionMemoKey(*memo_secret, program, opt_level,
                                      reach_opts, summary_reach, &*candidate);
          if (!key_info) {
            if (trace_memo) {
              std::cerr << "[partition-memo] invalid_or_tampered\n";
            }
            DiscardPartitionReplay(program, result, strategy, placement);
          } else {
            const auto t2 = std::chrono::steady_clock::now();
            if (DigestEqual(candidate->m_ProgramDigest,
                            key_info->m_ProgramDigest) &&
                MaterializePartitionMemo(program, *candidate, result,
                                         counters)) {
              const auto t3 = std::chrono::steady_clock::now();
              PopulateMemoryNames(program, result);
              const auto t4 = std::chrono::steady_clock::now();
              if (trace_memo) {
                auto ms = [](auto a, auto b) {
                  return std::chrono::duration<double, std::milli>(b - a)
                      .count();
                };
                std::cerr << "[partition-memo] hit " << memo_file.string()
                          << " read=" << ms(t0, t1) << "ms key=" << ms(t1, t2)
                          << "ms mat=" << ms(t2, t3) << "ms mem=" << ms(t3, t4)
                          << "ms\n";
              }
              return result;
            }
            if (has_unit_error()) {
              return result;
            }
            if (trace_memo) {
              size_t mismatch_u = SIZE_MAX;
              for (size_t u = 0; u < program.m_Units.size() &&
                                 u < candidate->m_UnitPlacements.size() &&
                                 u < key_info->m_UnitPlacements.size();
                   ++u) {
                if (!DigestEqual(candidate->m_UnitPlacements[u],
                                 key_info->m_UnitPlacements[u])) {
                  mismatch_u = u;
                  break;
                }
              }
              if (mismatch_u < program.m_Units.size()) {
                std::cerr << "[partition-memo] miss unit=" << mismatch_u << " ("
                          << program.m_Units[mismatch_u]->m_Module.m_Name << ")\n";
              } else {
                std::cerr << "[partition-memo] miss\n";
              }
            }
            DiscardPartitionReplay(program, result, strategy, placement);
          }
        }
      }
    }
  }

  MarkConformanceExports(program, result);

  result.m_ReachabilityPruned = pruning;
  ReachabilityReplay replay;
  if (const auto* summaries = program.m_BodySummaries) {
    replay = {summary_reach, summaries->m_Predict,
              &summaries->m_ReplayedFnInstanceCalls,
              summaries->m_ReplayedInstanceCalls};
  }
  std::optional<ReachablePlan> plan;
  const Reachability* reach = nullptr;
  if (pruning) {
    auto planned =
        PlanReachableInstances(program, result, reach_opts, replay, counters);
    if (!planned) {
      return std::unexpected(planned.error());
    }
    if (has_unit_error()) {
      return result;
    }
    plan.emplace(std::move(*planned));
    reach = &plan->m_Reach;
  }
  BuildCodegenUnits(program, result, strategy, reach);
  if (plan) {
    FinalizeReachableInstances(program, result, *plan, replay,
                               CheckInstanceVerdicts, borrow_work);
  } else {
    PlaceInstances(program, result, counters, CheckInstanceVerdicts);
  }
  if (has_unit_error()) {
    return result;
  }
  if (cross_unit) {
    IndexPlacedInstances(result);
  }
  PopulateMemoryNames(program, result);
  if (use_memo && memo_dir && memo_secret && plan) {
    auto key_info = ComputePartitionMemoKey(
        *memo_secret, program, opt_level, reach_opts, summary_reach, nullptr);
    if (!key_info) {
      if (trace_memo) {
        std::cerr << "[partition-memo] write failed: memo key error\n";
      }
    } else {
      PartitionMemo out_memo;
      out_memo.m_SlotKey = key_info->m_SlotKey;
      out_memo.m_ProgramDigest = key_info->m_ProgramDigest;
      out_memo.m_UnitInputs = std::move(key_info->m_UnitInputs);
      out_memo.m_UnitPlacements = std::move(key_info->m_UnitPlacements);
      if (CapturePartitionMemo(program, result, *plan, out_memo) &&
          WritePartitionMemo(*memo_secret, *memo_dir, out_memo) && trace_memo) {
        std::cerr << "[partition-memo] written "
                  << (*memo_dir / (ToHex(out_memo.m_SlotKey) + ".pmem")).string()
                  << "\n";
      }
    }
  }
  return result;
}

}  // namespace Agni
