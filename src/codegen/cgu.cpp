#include "codegen/cgu.hpp"

#include "base/digest.h"
#include "cache/partition_memo.h"
#include "codegen/instances.hpp"
#include "codegen/reachability.hpp"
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
namespace {
// D36: the source size one bucket covers.
constexpr size_t bucket_bytes = 65536;

void populate_memory_names(const Program& program, Partition& result) {
    auto is_memory = [&](const Type& type) -> bool {
        if (type.form == Type::Array) {
            return type.length != Type::unsized;
        }
        if (type.null_niche()) {
            return false;
        }
        if (type.form == Type::Optional || type.form == Type::Result) {
            return true;
        }
        return type.form == Type::Named && result.memory_names.contains(type.name.str());
    };
    const size_t est = (program.structures ? program.structures->size() : 0) +
                       (program.enumerations ? program.enumerations->size() : 0);
    result.memory_names.reserve(est);
    if (program.structures) {
        for (const auto& entry : *program.structures) {
            if (!entry.second->distinct) {
                result.memory_names.insert(entry.first);
            }
        }
    }
    if (program.enumerations) {
        for (const auto& entry : *program.enumerations) {
            if (!entry.second->has_backing_int()) {
                result.memory_names.insert(entry.first);
            }
        }
    }
    if (program.structures) {
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& entry : *program.structures) {
                if (entry.second->distinct && !result.memory_names.contains(entry.first) &&
                    is_memory(entry.second->fields[0].type)) {
                    result.memory_names.insert(entry.first);
                    changed = true;
                }
            }
        }
    }
}

void mark_conformance_exports(const Program& program, Partition& result) {
    // R4d d1: a vtable (emitted in whichever CGU coerces `&T` to `&I`) points at T's
    // conformance methods, so they are `hidden`. The set depends only on the conformance's own
    // unit, so a cached object of that unit stays valid.
    for (const auto& [key, met] : program.conformance_methods) {
        if (met.first && met.first->generics.empty()) {
            result.exported.insert(met.first);
        }
    }
    for (const auto& unit : program.units) {
        for (const auto& f : unit->module.functions) {
            if (f.conformance_statement && f.generics.empty()) {
                result.exported.insert(&f);
            }
        }
        for (const auto& fp : unit->module.synthesized_methods) {
            if (fp->conformance_statement && fp->generics.empty()) {
                result.exported.insert(fp.get());
            }
        }
    }
}
} // namespace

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

Partition partition(const Program& program, int opt_level) {
    return partition(program, opt_level, ReachabilityOptions{});
}

Partition partition(const Program& program, int opt_level, const ReachabilityOptions& reach_opts,
                    const SummaryReachMap* summary_reach, uint64_t* borrow_work) {
    namespace fs = std::filesystem;
    const bool optimize = opt_level > 0;
    const bool whole_program = optimize && o2_cgus() == O2Cgus::whole;
    const bool cross_unit = opt_level >= 2 && o2_cgus() == O2Cgus::module;
    auto init_base = [&](Partition& result) {
        result.instances_owned = !whole_program && instance_placement() == InstancePlacement::owned;
        result.cross_unit_inline = cross_unit;
        result.cross_unit_budget = cross_unit_inline_budget();
        size_t est_fns = 0, est_consts = 0, est_globals = 0;
        for (const auto& unit : program.units) {
            est_fns += unit->module.functions.size() + unit->module.synthesized_methods.size();
            est_consts += unit->module.constants.size();
            est_globals += unit->module.globals.size();
        }
        result.functions.reserve(est_fns);
        if (cross_unit) {
            result.function_units.reserve(est_fns);
        }
        result.constants.reserve(est_consts);
        result.statics.reserve(est_globals);
        for (size_t index = 0; index < program.units.size(); ++index) {
            const auto& unit = program.units[index];
            auto add_fn = [&](const Function& f) {
                if (!f.generics.empty()) {
                    return; // D115: generic bodies lower per instance (R4c c4)
                }
                result.functions.emplace(f.link_name, &f);
                if (cross_unit) {
                    result.function_units.emplace(&f, index);
                }
                if (f.async_poll) {
                    // R9 step 4: an async fn's state-machine poll lowers beside it.
                    result.functions.emplace(f.async_poll->link_name, f.async_poll);
                }
            };
            for (const auto& f : unit->module.functions) {
                add_fn(f);
            }
            for (const auto& fp : unit->module.synthesized_methods) {
                add_fn(*fp);
            }
            for (const auto& c : unit->module.constants) {
                result.constants.emplace(c.link_name, &c);
            }
            for (const auto& g : unit->module.globals) {
                if (g.c_extern) {
                    result.foreign_globals.emplace(g.link_name.empty() ? g.name : g.link_name, &g);
                }
                if (g.is_static) {
                    result.statics.emplace(g.link_name, &g);
                }
            }
        }
    };

    Partition result;
    init_base(result);
    auto discard_memo = [&] {
        // Concrete generic async frames live in Program, but their async_fn
        // points into the partition. A failed replay can leave even a partially
        // transformed frame behind. Restore the template-only state before
        // normal reachability walks the operation types again.
        if (program.partition_mutated_async) {
            for (const auto& op : program.structure_instances) {
                if (op->instance_of && op->instance_of->async_fn && op->async_fn) {
                    op->async_fn = nullptr;
                    op->async_slots.clear();
                    op->async_states = 0;
                    op->fields.clear();
                }
            }
        }
        result = Partition{};
        init_base(result);
    };

    const bool pruning = reachability_enabled(reach_opts);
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
                        populate_memory_names(program, result);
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
                    discard_memo();
                }
            } catch (const std::exception&) {
                if (trace_memo) {
                    std::cerr << "[partition-memo] invalid_or_tampered\n";
                }
                discard_memo();
            }
        }
    }

    mark_conformance_exports(program, result);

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
    for (size_t index = 0; index < program.units.size(); ++index) {
        const auto& mod = program.units[index]->module;
        for (const auto& f : mod.functions) {
            if (f.c_abi == Function::CAbi::Extern &&
                (!reach || reach->reachable_extern_functions.contains(&f))) {
                result.reached_extern_functions.emplace_back(index, &f);
            }
        }
        for (const auto& g : mod.globals) {
            if (g.c_extern && (!reach || reach->reachable_extern_globals.contains(&g))) {
                result.reached_extern_globals.emplace_back(index, &g);
            }
        }
    }

    auto fn_kept = [&](const Function& f) {
        return f.generics.empty() && (!reach || reach->reachable_functions.contains(&f));
    };
    auto fn_ptr = [&](const Function& f) -> const Function* {
        if (reach) {
            if (const auto it = reach->expanded_non_generic.find(&f);
                it != reach->expanded_non_generic.end()) {
                return it->second;
            }
        }
        return &f;
    };

    if (whole_program) {
        Cgu whole;
        whole.whole_program = true;
        whole.entry = true;
        whole.statics = !reach || !reach->reachable_statics.empty();
        for (size_t index : program.order) {
            for (const auto& f : program.units[index]->module.functions) {
                if (!fn_kept(f)) {
                    continue;
                }
                whole.fns.push_back({index, fn_ptr(f)});
                if (f.async_poll) {
                    whole.fns.push_back({index, f.async_poll});
                }
            }
            for (const auto& fp : program.units[index]->module.synthesized_methods) {
                if (!fn_kept(*fp)) {
                    continue;
                }
                whole.fns.push_back({index, fn_ptr(*fp)});
                if (fp->async_poll) {
                    whole.fns.push_back({index, fp->async_poll});
                }
            }
        }
        result.cgus.push_back(std::move(whole));
        if (plan) {
            finalize_reachable_instances(program, result, *plan, replay, borrow_work);
        } else {
            place_instances(program, result);
        }
        populate_memory_names(program, result);
        return result;
    }

    result.cgus.reserve(program.order.size());
    if (cross_unit) {
        result.unit_buckets.assign(program.units.size(), 1);
        // G0.3 A3: a single-file build gives the root and its modules an empty package id, so
        // only std is not the root there.
        result.unit_origins.resize(program.units.size(), CopyOrigin::root);
        for (size_t index = 0; index < program.units.size(); ++index) {
            const auto& unit = *program.units[index];
            result.unit_origins[index] = unit.shipped_std                        ? CopyOrigin::std
                                         : same_package(unit, *program.units[0]) ? CopyOrigin::root
                                                                                 : CopyOrigin::dep;
        }
    }
    for (size_t index : program.order) {
        const auto& unit = *program.units[index];
        const auto& functions = unit.module.functions;
        const bool has_static =
            std::any_of(unit.module.globals.begin(), unit.module.globals.end(), [&](const auto& g) {
                return g.is_static && (!reach || reach->reachable_statics.contains(&g));
            });
        std::vector<const Function*> live_fns;
        live_fns.reserve(functions.size() + unit.module.synthesized_methods.size());
        for (const auto& f : functions) {
            if (fn_kept(f)) {
                live_fns.push_back(&f);
            }
        }
        for (const auto& fp : unit.module.synthesized_methods) {
            if (fn_kept(*fp)) {
                live_fns.push_back(fp.get());
            }
        }
        if (reach && index != 0 && live_fns.empty() && !has_static) {
            continue;
        }
        // D36: a unit over bucket_bytes splits into K = ceil(bytes / bucket_bytes) buckets.
        const size_t bytes = unit.source->text.size();
        const size_t buckets = std::max<size_t>(1, bytes == 0 ? 0 : (bytes - 1) / bucket_bytes + 1);
        const size_t first = result.cgus.size();
        if (cross_unit) {
            result.unit_buckets[index] = buckets;
        }
        for (size_t bucket = 0; bucket < buckets; ++bucket) {
            Cgu cgu;
            cgu.unit = index;
            cgu.bucket = bucket;
            cgu.buckets = buckets;
            result.cgus.push_back(std::move(cgu));
        }
        if (buckets == 1) {
            for (const Function* f : live_fns) {
                result.cgus[first].fns.push_back({index, fn_ptr(*f)});
                if (f->async_poll) {
                    result.cgus[first].fns.push_back({index, f->async_poll});
                }
            }
        } else {
            // R10.3: greedy LPT bin-packing by function source span weight across `buckets` keeps
            // bucketed units balanced while preserving declaration order inside each bucket.
            struct BucketItem {
                const Function* fn;
                const Function* poll;
                size_t order;
                size_t weight;
            };
            std::vector<BucketItem> items;
            items.reserve(live_fns.size());
            const auto span_weight = [](const Function& f) -> size_t {
                return f.span.end > f.span.start ? f.span.end - f.span.start : 0;
            };
            for (const Function* f : live_fns) {
                size_t w = span_weight(*f) + 64;
                if (f->async_poll) {
                    w += span_weight(*f->async_poll);
                }
                items.push_back({fn_ptr(*f), f->async_poll, items.size(), w});
            }
            std::vector<size_t> order(items.size());
            for (size_t i = 0; i < items.size(); ++i) {
                order[i] = i;
            }
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                if (items[a].weight != items[b].weight) {
                    return items[a].weight > items[b].weight;
                }
                return items[a].order < items[b].order;
            });
            std::vector<size_t> bucket_weights(buckets, 0);
            std::vector<size_t> assigned(items.size(), 0);
            for (const size_t i : order) {
                const auto best = std::min_element(bucket_weights.begin(), bucket_weights.end());
                const size_t bucket = static_cast<size_t>(best - bucket_weights.begin());
                assigned[i] = bucket;
                bucket_weights[bucket] += items[i].weight;
            }
            for (size_t i = 0; i < items.size(); ++i) {
                auto& dest = result.cgus[first + assigned[i]].fns;
                dest.push_back({index, items[i].fn});
                if (items[i].poll) {
                    dest.push_back({index, items[i].poll});
                }
            }
        }
        if (buckets > 1) {
            const bool keep_empty_zero =
                reach ? (index == 0 || has_static)
                      : ((functions.empty() && unit.module.synthesized_methods.empty()) ||
                         has_static);
            const auto begin = result.cgus.begin() + static_cast<std::ptrdiff_t>(first);
            const auto kept = std::remove_if(begin, result.cgus.end(), [&](const Cgu& cgu) {
                return cgu.fns.empty() && (!keep_empty_zero || cgu.bucket != 0);
            });
            result.cgus.erase(kept, result.cgus.end());
        }
        if (first < result.cgus.size()) {
            result.cgus[first].statics = reach ? has_static : true;
        }
    }
    // The entry point (and the fault hooks) go to the first CGU of unit 0.
    for (auto& cgu : result.cgus) {
        if (cgu.unit == 0) {
            cgu.entry = true;
            break;
        }
    }
    if (plan) {
        finalize_reachable_instances(program, result, *plan, replay, borrow_work);
    } else {
        place_instances(program, result);
    }
    if (cross_unit) {
        for (size_t i = 0; i < result.instances.size(); ++i) {
            result.function_units.emplace(result.instances[i].get(), result.instance_units[i]);
            result.instance_indices.emplace(result.instances[i].get(), i);
        }
    }
    populate_memory_names(program, result);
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
