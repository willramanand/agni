#include "codegen/cgu.hpp"

#include "base/digest.h"
#include "cache/partition_memo.h"
#include "codegen/instances.hpp"
#include "partition/reachability.h"
#include "partition/codegen_units.h"
#include "hash.hpp"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "platform/environment.h"
#include "cache/summary.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <utility>
#include <vector>

namespace crux {

O2Cgus o2_cgus() {
    // D-P2.30: per-module CGUs by default; read once (a build partitions twice: emit + build).
    static const O2Cgus value = [] {
        const auto raw = EnvironmentValue("AGNI_INTERNAL_O2_CGUS");
        return raw && *raw == "whole" ? O2Cgus::whole : O2Cgus::module;
    }();
    return value;
}
const char* o2_cgus_name(O2Cgus strategy) {
    return strategy == O2Cgus::whole ? "whole" : "module";
}
InstancePlacement instance_placement() {
    // Read once (a build partitions more than once: emit + build).
    static const InstancePlacement value = [] {
        const auto raw = EnvironmentValue("AGNI_INTERNAL_INSTANCES");
        return raw && *raw == "copies" ? InstancePlacement::copies : InstancePlacement::owned;
    }();
    return value;
}

Partition partition(Program& program, int opt_level) {
    return partition(program, opt_level, ReachabilityOptions{});
}

Partition partition(Program& program, int opt_level, const ReachabilityOptions& reach_opts,
                    const SummaryReachMap* summary_reach, uint64_t* borrow_work) {
    namespace fs = std::filesystem;
    const bool optimize = opt_level > 0;
    const bool whole_program = optimize && o2_cgus() == O2Cgus::whole;
    const bool cross_unit = opt_level >= 2 && o2_cgus() == O2Cgus::module;
    const auto strategy = whole_program ? PartitionStrategy::kWholeProgram
                          : cross_unit ? PartitionStrategy::kCrossUnit
                                       : PartitionStrategy::kPerUnit;
    Partition result;
    InitializePartition(program, result, strategy);

    const bool pruning = ReachabilityEnabled(reach_opts);
    const bool use_memo = !whole_program && pruning && partition_memo_enabled() &&
                          (!program.body_summaries || program.body_summaries->read) &&
                          !instance_recheck_forced() && !program.units.empty();
    const bool trace_memo = EnvironmentValue("AGNI_INTERNAL_TRACE_PARTITION_MEMO") == "1";
    std::optional<fs::path> memo_dir;
    std::optional<Digest> memo_secret;
    if (use_memo) {
        memo_dir = partition_memo_directory();
        if (memo_dir) {
            try {
                const auto t0 = std::chrono::steady_clock::now();
                memo_secret =
                    program.body_summaries ? program.body_summaries->secret : cache_secret();
                const Digest slot_key =
                    compute_partition_slot_key(*memo_secret, program, opt_level, reach_opts);
                const fs::path memo_file = *memo_dir / (to_hex(slot_key) + ".pmem");
                const auto candidate = read_partition_memo(
                    *memo_secret, memo_file, partition_memo_size_bound(program.units.size()));
                const auto t1 = std::chrono::steady_clock::now();
                if (!candidate) {
                    if (trace_memo) {
                        std::error_code ec;
                        const bool existed = fs::exists(memo_file, ec) && !ec;
                        std::cerr << (existed ? "[partition-memo] invalid_or_tampered\n"
                                              : "[partition-memo] miss\n");
                    }
                } else {
                    const auto key_info = compute_partition_memo_key(
                        *memo_secret, program, opt_level, reach_opts, summary_reach, &*candidate);
                    const auto t2 = std::chrono::steady_clock::now();
                    if (DigestEqual(candidate->program_digest, key_info.program_digest) &&
                        materialize_partition_memo(program, *candidate, result)) {
                        const auto t3 = std::chrono::steady_clock::now();
                        PopulateMemoryNames(program, result);
                        const auto t4 = std::chrono::steady_clock::now();
                        if (trace_memo) {
                            auto ms = [](auto a, auto b) {
                                return std::chrono::duration<double, std::milli>(b - a).count();
                            };
                            std::cerr << "[partition-memo] hit " << memo_file.string()
                                      << " read=" << ms(t0, t1) << "ms key=" << ms(t1, t2)
                                      << "ms mat=" << ms(t2, t3) << "ms mem=" << ms(t3, t4)
                                      << "ms\n";
                        }
                        return result;
                    }
                    if (trace_memo) {
                        size_t mismatch_u = SIZE_MAX;
                        for (size_t u = 0;
                             u < program.units.size() && u < candidate->unit_placements.size() &&
                             u < key_info.unit_placements.size();
                             ++u) {
                            if (!DigestEqual(candidate->unit_placements[u],
                                              key_info.unit_placements[u])) {
                                mismatch_u = u;
                                break;
                            }
                        }
                        if (mismatch_u < program.units.size()) {
                            std::cerr << "[partition-memo] miss unit=" << mismatch_u << " ("
                                      << program.units[mismatch_u]->module.name << ")\n";
                        } else {
                            std::cerr << "[partition-memo] miss\n";
                        }
                    }
                    DiscardPartitionReplay(program, result, strategy);
                }
            } catch (const std::exception&) {
                if (trace_memo) {
                    std::cerr << "[partition-memo] invalid_or_tampered\n";
                }
                DiscardPartitionReplay(program, result, strategy);
            }
        }
    }

    MarkConformanceExports(program, result);

    result.reachability_pruned = pruning;
    ReachabilityReplay replay;
    if (const auto* summaries = program.body_summaries) {
        replay = {summary_reach, summaries->predict, &summaries->replayed_fn_instance_calls,
                  summaries->replayed_instance_calls};
    }
    std::optional<ReachablePlan> plan;
    const Reachability* reach = nullptr;
    if (pruning) {
        plan.emplace(plan_reachable_instances(program, result, reach_opts, replay));
        reach = &plan->reach;
    }
    BuildCodegenUnits(program, result, strategy, reach);
    if (plan) {
        finalize_reachable_instances(program, result, *plan, replay, borrow_work);
    } else {
        place_instances(program, result);
    }
    if (cross_unit) {
        IndexPlacedInstances(result);
    }
    PopulateMemoryNames(program, result);
    if (use_memo && memo_dir && memo_secret && plan) {
        try {
            auto key_info = compute_partition_memo_key(*memo_secret, program, opt_level, reach_opts,
                                                       summary_reach, nullptr);
            PartitionMemo out_memo;
            out_memo.slot_key = key_info.slot_key;
            out_memo.program_digest = key_info.program_digest;
            out_memo.unit_inputs = std::move(key_info.unit_inputs);
            out_memo.unit_placements = std::move(key_info.unit_placements);
            if (capture_partition_memo(program, result, &*plan, out_memo) &&
                write_partition_memo(*memo_secret, *memo_dir, out_memo) && trace_memo) {
                std::cerr << "[partition-memo] written "
                          << (*memo_dir / (to_hex(out_memo.slot_key) + ".pmem")).string() << "\n";
            }
        } catch (const std::exception& ex) {
            // Best effort: never fail a build on partition memo write error.
            if (trace_memo) {
                std::cerr << "[partition-memo] write failed: " << ex.what() << "\n";
            }
        }
    }
    return result;
}
} // namespace crux
