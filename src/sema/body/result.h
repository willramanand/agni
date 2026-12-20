#ifndef AGNI_SRC_SEMA_BODY_RESULT_H_
#define AGNI_SRC_SEMA_BODY_RESULT_H_

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "model/body_checks.h"
#include "model/body_effects.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/surface_hash.h"
#include "model/type.h"
#include "sema/body/instance_request.h"
#include "sema/body/task_plan.h"

namespace crux {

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

}  // namespace crux

#endif  // AGNI_SRC_SEMA_BODY_RESULT_H_
