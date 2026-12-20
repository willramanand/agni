#ifndef AGNI_SRC_SEMA_BODY_TASK_PLAN_H_
#define AGNI_SRC_SEMA_BODY_TASK_PLAN_H_

#include <cstddef>
#include <cstdint>
#include <tuple>
#include <vector>


namespace crux {

struct Program;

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

// Assigns non-overlapping local symbol intervals `[base_symbol, base_symbol + stride)` in fixed
// `(unit_index, is_synthesized, decl_index)` order for all eligible functions in `unit_order`.
std::vector<BodyTaskKey> plan_body_tasks(const Program& program,
                                                const std::vector<size_t>& unit_order,
                                                int32_t initial_base_symbol,
                                                int32_t symbol_stride = 1 << 16,
                                                bool include_synthesized = true);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_BODY_TASK_PLAN_H_
