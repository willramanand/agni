#include "sema/body/task_plan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "model/program.h"
#include "model/unit.h"

namespace crux {

// Assigns non-overlapping local symbol intervals `[base_symbol, base_symbol + stride)` in fixed
// `(unit_index, is_synthesized, decl_index)` order for all eligible functions in `unit_order`.
std::vector<BodyTaskKey> plan_body_tasks(const Program& program,
                                                const std::vector<size_t>& unit_order,
                                                int32_t initial_base_symbol,
                                                int32_t symbol_stride,
                                                bool include_synthesized) {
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

}  // namespace crux
