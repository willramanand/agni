#include "sema/body/merge.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "model/body_checks.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/unit.h"
#include "sema/body/instance_request.h"
#include "sema/body/result.h"
#include "source/source_file.h"

namespace crux {

namespace {
void sort_body_results(std::vector<BodyResult>& results) {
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

std::string canonical_instance_request_id(const DeferredInstanceRequest& req) {
    return std::to_string(static_cast<unsigned>(req.kind)) + ":" + req.canonical_key;
}
}  // namespace

BodyMergeStats merge_body_results(Program& program, std::vector<BodyResult>& results,
                   const std::function<void(const BodyResult&, const DeferredInstanceRequest&)>&
                       on_unique_instance,
                   const std::function<void(const BodyResult&)>& on_unit_effects) {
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

}  // namespace crux
