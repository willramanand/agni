#pragma once

// L4.10 Part 1: Deterministic per-function BodyResult accumulator and thread-pool dispatch
// harness for parallel body checking (`Phases::bodies()`).
//
// Each body-check worker operates strictly on its own pre-allocated `BodyResult` slot,
// accumulating diagnostics, warnings, local symbol allocations, L4.2 effects, L4.4 surface
// dependencies, and canonical instance/poll/check requests without mutating shared `Program`
// or `Source` containers concurrently. After the frontend worker pool joins, `merge_body_results`
// commits all outputs in fixed `(unit_index, is_synthesized, decl_index)` order so diagnostics,
// instance deduplication, symbols, and effect logs remain byte-identical across `--jobs 1` and
// `--jobs N`.

#include "codegen/pool.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "model/body_checks.h"
#include "model/body_effects.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/surface_hash.h"
#include "model/type.h"
#include "platform/environment.h"
#include "source/source_file.h"
#include "source/span.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux {

// Kill switch (`AGNI_PARALLEL_BODIES=off|0|false`).
inline bool parallel_bodies_enabled() {
    if (const auto val = AgniEnv("PARALLEL_BODIES")) {
        std::string low = *val;
        for (char& c : low) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (low == "off" || low == "0" || low == "false") {
            return false;
        }
    }
    return true;
}

inline size_t body_check_workers(size_t task_count, size_t explicit_jobs = 0) {
    if (task_count <= 1 || !parallel_bodies_enabled()) {
        return 1;
    }
    if (explicit_jobs > 0) {
        return std::min(explicit_jobs, task_count);
    }
    return std::max<size_t>(1, frontend_workers(task_count));
}

// Deterministic identity and reserved local symbol budget for one function body task.
struct BodyTaskKey {
    size_t unit_index = 0;
    uint32_t decl_index = 0;
    bool is_synthesized = false;
    int32_t base_symbol = 0;
    int32_t symbol_stride = 0;

    bool operator==(const BodyTaskKey& other) const noexcept {
        return unit_index == other.unit_index && is_synthesized == other.is_synthesized &&
               decl_index == other.decl_index;
    }

    bool operator<(const BodyTaskKey& other) const noexcept {
        return std::tie(unit_index, is_synthesized, decl_index) <
               std::tie(other.unit_index, other.is_synthesized, other.decl_index);
    }
};

struct DeferredInstanceRequest {
    enum class Kind : uint8_t {
        kStructureInstance = 0,
        kEnumerationInstance = 1,
        kTuple = 2,
        kResultShape = 3,
    };
    Kind kind{};
    std::string canonical_key;
    std::string template_name;
    std::vector<Type> args;
    Span use_span{};
};

struct BodyLocalLoans {
    std::vector<bool> replaces_parameters;
    ReceiverView inferred_receiver_view;
    std::vector<ReplacementCall> replacement_calls;
    uint64_t borrow_work = 0;
};

struct BodyTelemetry {
    size_t bodies_checked = 0;
    size_t borrow_runs = 0;
    uint64_t borrow_work = 0;
    size_t instances_requested = 0;
};

// Worker-local accumulator for one function / synthesized method body check.
struct BodyResult {
    BodyTaskKey key{};
    int32_t next_local_symbol = 0;
    bool symbol_budget_exhausted = false;
    bool stopped = false;

    std::vector<Diagnostic> diagnostics;
    std::vector<Diagnostic> warnings;
    std::optional<BodyLocalLoans> loans;

    std::vector<DeferredInstanceRequest> instance_requests;
    std::vector<std::unique_ptr<Structure>> closure_environments;
    std::vector<std::unique_ptr<Function>> async_polls;
    std::vector<ProgramConstForReq> const_for_reqs;
    std::vector<ProgramGenericCallEdge> generic_edges;
    std::vector<ProgramStaticAssertReq> static_assert_reqs;

    std::vector<RecordedEffect> effects;
    std::vector<SurfaceDependency> surface_deps;
    BodyTelemetry telemetry{};

    void reset_for(const BodyTaskKey& task_key) {
        key = task_key;
        next_local_symbol = task_key.base_symbol;
        symbol_budget_exhausted = false;
        stopped = false;
        diagnostics.clear();
        warnings.clear();
        loans.reset();
        instance_requests.clear();
        closure_environments.clear();
        async_polls.clear();
        const_for_reqs.clear();
        generic_edges.clear();
        static_assert_reqs.clear();
        effects.clear();
        surface_deps.clear();
        telemetry = {};
    }

    int32_t alloc_symbol() noexcept {
        if (key.base_symbol < 0 || key.symbol_stride <= 0 || next_local_symbol < 0) {
            symbol_budget_exhausted = true;
            return -1;
        }
        const int64_t limit = std::min<int64_t>(static_cast<int64_t>(INT32_MAX),
                                                static_cast<int64_t>(key.base_symbol) +
                                                    static_cast<int64_t>(key.symbol_stride));
        if (static_cast<int64_t>(next_local_symbol) >= limit) {
            symbol_budget_exhausted = true;
            return -1;
        }
        return next_local_symbol++;
    }

    void record_diagnostic(Diagnostic diagnostic) {
        diagnostic.sequence = diagnostics.size() + 1;
        diagnostics.push_back(std::move(diagnostic));
    }

    void record_warning(Diagnostic warning) {
        warning.sequence = warnings.size() + 1;
        warnings.push_back(std::move(warning));
    }

    void record_instance(DeferredInstanceRequest req) {
        ++telemetry.instances_requested;
        instance_requests.push_back(std::move(req));
    }

    void record_effect(RecordedEffect effect) {
        effects.push_back(std::move(effect));
    }
};

struct BodyMergeStats {
    size_t tasks_merged = 0;
    size_t stopped_count = 0;
    size_t symbol_overflow_count = 0;
    size_t diagnostics_merged = 0;
    size_t warnings_merged = 0;
    size_t unique_instances_committed = 0;
    size_t duplicate_instances_deduped = 0;
    size_t closures_committed = 0;
    size_t async_polls_committed = 0;
    size_t effects_merged = 0;
    BodyTelemetry telemetry{};
};

// Assigns non-overlapping local symbol intervals `[base_symbol, base_symbol + stride)` in fixed
// `(unit_index, is_synthesized, decl_index)` order for all eligible functions in `unit_order`.
inline std::vector<BodyTaskKey> plan_body_tasks(const Program& program,
                                                const std::vector<size_t>& unit_order,
                                                int32_t initial_base_symbol,
                                                int32_t symbol_stride = 1 << 16,
                                                bool include_synthesized = true) {
    if (initial_base_symbol < 0 || symbol_stride <= 0) {
        throw std::invalid_argument(
            "plan_body_tasks: initial_base_symbol must be >= 0 and symbol_stride > 0");
    }
    // A stopped serial prefix can leave the batch empty. Workers may only read
    // checker state for units whose prefix actually completed.
    if (unit_order.empty()) {
        return {};
    }
    std::vector<size_t> ordered_units = unit_order;
    std::sort(ordered_units.begin(), ordered_units.end());
    ordered_units.erase(std::unique(ordered_units.begin(), ordered_units.end()),
                        ordered_units.end());

    struct Pending {
        size_t ui;
        uint32_t di;
        bool synth;
    };
    std::vector<Pending> pending;
    for (const size_t ui : ordered_units) {
        if (ui >= program.units.size() || !program.units[ui]) {
            continue;
        }
        const auto& u = *program.units[ui];
        if (u.snapshot_hydrated) {
            continue;
        }
        for (uint32_t fi = 0; fi < u.module.functions.size(); ++fi) {
            const auto& f = u.module.functions[fi];
            if (!f.poisoned && !f.placeholder && !f.summary_skipped) {
                pending.push_back({ui, fi, false});
            }
        }
        if (include_synthesized) {
            for (uint32_t si = 0; si < u.module.synthesized_methods.size(); ++si) {
                const auto& sm = u.module.synthesized_methods[si];
                if (sm && !sm->poisoned && !sm->placeholder && !sm->summary_skipped) {
                    pending.push_back({ui, si, true});
                }
            }
        }
    }
    if (pending.empty()) {
        return {};
    }

    const int64_t available =
        static_cast<int64_t>(INT32_MAX) - static_cast<int64_t>(initial_base_symbol);
    if (available < static_cast<int64_t>(pending.size())) {
        throw std::runtime_error("plan_body_tasks: symbol address space exhausted");
    }
    const int32_t effective_stride = static_cast<int32_t>(
        std::min<int64_t>(symbol_stride, available / static_cast<int64_t>(pending.size())));

    std::vector<BodyTaskKey> keys;
    keys.reserve(pending.size());
    int64_t next_base = initial_base_symbol;
    for (const auto& p : pending) {
        keys.push_back(
            BodyTaskKey{p.ui, p.di, p.synth, static_cast<int32_t>(next_base), effective_stride});
        next_base += effective_stride;
    }
    return keys;
}

inline void sort_body_results(std::vector<BodyResult>& results) {
    std::stable_sort(results.begin(), results.end(),
                     [](const BodyResult& a, const BodyResult& b) { return a.key < b.key; });
    for (auto& r : results) {
        std::stable_sort(
            r.diagnostics.begin(), r.diagnostics.end(),
            [](const Diagnostic& a, const Diagnostic& b) { return a.sequence < b.sequence; });
        std::stable_sort(
            r.warnings.begin(), r.warnings.end(),
            [](const Diagnostic& a, const Diagnostic& b) { return a.sequence < b.sequence; });
    }
}

inline std::string canonical_instance_request_id(const DeferredInstanceRequest& req) {
    return std::to_string(static_cast<unsigned>(req.kind)) + ":" + req.canonical_key;
}

inline BodyMergeStats
merge_body_results(Program& program, std::vector<BodyResult>& results,
                   const std::function<void(const BodyResult&, const DeferredInstanceRequest&)>&
                       on_unique_instance = {},
                   const std::function<void(const BodyResult&)>& on_unit_effects = {}) {
    sort_body_results(results);

    uint64_t next_diag_seq = 0;
    uint64_t next_warn_seq = 0;
    for (const auto& u : program.units) {
        if (!u || !u->source) {
            continue;
        }
        for (const auto& d : u->source->diagnostics) {
            next_diag_seq = std::max(next_diag_seq, d.sequence);
        }
        for (const auto& w : u->source->warnings) {
            next_warn_seq = std::max(next_warn_seq, w.sequence);
        }
    }

    std::unordered_set<std::string> seen_instances;
    BodyMergeStats stats{};

    for (auto& r : results) {
        ++stats.tasks_merged;
        if (r.stopped) {
            ++stats.stopped_count;
        }
        if (r.symbol_budget_exhausted) {
            ++stats.symbol_overflow_count;
        }
        stats.telemetry.bodies_checked += r.telemetry.bodies_checked;
        stats.telemetry.borrow_runs += r.telemetry.borrow_runs;
        stats.telemetry.borrow_work += r.telemetry.borrow_work;
        stats.telemetry.instances_requested += r.telemetry.instances_requested;
        stats.effects_merged += r.effects.size();

        Source* unit_source =
            (r.key.unit_index < program.units.size() && program.units[r.key.unit_index])
                ? program.units[r.key.unit_index]->source
                : nullptr;
        if (unit_source) {
            for (auto& d : r.diagnostics) {
                d.sequence = ++next_diag_seq;
                unit_source->diagnostics.push_back(std::move(d));
                ++stats.diagnostics_merged;
            }
            for (auto& w : r.warnings) {
                w.sequence = ++next_warn_seq;
                unit_source->warnings.push_back(std::move(w));
                ++stats.warnings_merged;
            }
        }

        if (r.loans && r.key.unit_index < program.units.size() && program.units[r.key.unit_index]) {
            auto& u = *program.units[r.key.unit_index];
            Function* fn = nullptr;
            if (!r.key.is_synthesized && r.key.decl_index < u.module.functions.size()) {
                fn = &u.module.functions[r.key.decl_index];
            } else if (r.key.is_synthesized &&
                       r.key.decl_index < u.module.synthesized_methods.size()) {
                fn = u.module.synthesized_methods[r.key.decl_index].get();
            }
            if (fn) {
                fn->replaces_parameters = std::move(r.loans->replaces_parameters);
                fn->inferred_receiver_view = std::move(r.loans->inferred_receiver_view);
                fn->replacement_calls = std::move(r.loans->replacement_calls);
            }
        }

        for (const auto& req : r.instance_requests) {
            const std::string dedup_id = canonical_instance_request_id(req);
            if (!seen_instances.insert(dedup_id).second) {
                ++stats.duplicate_instances_deduped;
                continue;
            }
            ++stats.unique_instances_committed;
            if (on_unique_instance) {
                on_unique_instance(r, req);
            }
        }

        for (auto& env : r.closure_environments) {
            if (env) {
                program.closure_environments.push_back(std::move(env));
                ++stats.closures_committed;
            }
        }
        for (auto& poll : r.async_polls) {
            if (poll) {
                program.async_polls.push_back(std::move(poll));
                ++stats.async_polls_committed;
            }
        }

        if (!r.const_for_reqs.empty() || !r.generic_edges.empty() ||
            !r.static_assert_reqs.empty()) {
            if (!program.non_root_body_checks) {
                program.non_root_body_checks = std::make_shared<ProgramBodyChecks>();
            }
            auto& dst = *program.non_root_body_checks;
            for (auto& req : r.const_for_reqs) {
                dst.const_for_reqs.push_back(std::move(req));
            }
            for (auto& edge : r.generic_edges) {
                dst.generic_edges.push_back(std::move(edge));
            }
            for (auto& req : r.static_assert_reqs) {
                dst.static_assert_reqs.push_back(std::move(req));
            }
        }

        if (on_unit_effects && (!r.effects.empty() || !r.surface_deps.empty())) {
            on_unit_effects(r);
        }
    }

    return stats;
}

// Dispatches `tasks` across up to `workers` frontend worker threads (`run_frontend_pool`), writing
// each task into its disjoint pre-allocated `BodyResult` slot, rethrowing any non-`Stop` failure in
// task order, and merging deterministically in `(unit_index, is_synthesized, decl_index)` order.
template <typename TaskFn>
BodyMergeStats run_parallel_body_checks(
    Program& program, const std::vector<BodyTaskKey>& keys, size_t explicit_jobs, TaskFn&& run_one,
    std::vector<BodyResult>* out_results = nullptr,
    const std::function<void(const BodyResult&, const DeferredInstanceRequest&)>&
        on_unique_instance = {},
    const std::function<void(const BodyResult&)>& on_unit_effects = {}) {
    std::vector<BodyResult> local_results(keys.size());
    for (size_t i = 0; i < keys.size(); ++i) {
        local_results[i].reset_for(keys[i]);
    }

    const size_t workers = body_check_workers(keys.size(), explicit_jobs);
    const std::vector<std::exception_ptr> exceptions =
        run_frontend_pool(workers, keys.size(), [&](size_t idx) -> bool {
            try {
                run_one(local_results[idx]);
            } catch (const Stop&) {
                local_results[idx].stopped = true;
            }
            return true;
        });

    for (const auto& ep : exceptions) {
        if (ep) {
            std::rethrow_exception(ep);
        }
    }

    BodyMergeStats stats =
        merge_body_results(program, local_results, on_unique_instance, on_unit_effects);
    if (out_results) {
        *out_results = std::move(local_results);
    }
    return stats;
}

struct BodyCheckRunStats {
    uint64_t tasks = 0;
    uint64_t workers = 1;
    uint64_t fallbacks = 0;
    uint64_t deferred_waves = 0;
    uint64_t unique_instances = 0;
    uint64_t deduped_instances = 0;
};

inline BodyCheckRunStats& body_check_run_stats_slot() noexcept {
    static thread_local BodyCheckRunStats slot;
    return slot;
}

inline void set_last_body_check_run_stats(const BodyCheckRunStats& stats) noexcept {
    body_check_run_stats_slot() = stats;
}

inline BodyCheckRunStats last_body_check_run_stats() noexcept {
    return body_check_run_stats_slot();
}

} // namespace crux
