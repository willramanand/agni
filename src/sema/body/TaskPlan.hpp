#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <tuple>
#include <vector>

namespace Agni
{

struct Program;

// Deterministic identity and reserved local symbol budget for one function body
// task.
struct BodyTaskKey
{
    size_t m_UnitIndex = 0;
    uint32_t m_DeclIndex = 0;
    bool m_IsSynthesized = false;
    int32_t m_BaseSymbol = 0;
    int32_t m_SymbolStride = 0;

    auto operator==(const BodyTaskKey& other) const noexcept -> bool
    {
        return m_UnitIndex == other.m_UnitIndex && m_IsSynthesized == other.m_IsSynthesized &&
               m_DeclIndex == other.m_DeclIndex;
    }

    auto operator<(const BodyTaskKey& other) const noexcept -> bool
    {
        return std::tie(m_UnitIndex, m_IsSynthesized, m_DeclIndex) <
               std::tie(other.m_UnitIndex, other.m_IsSynthesized, other.m_DeclIndex);
    }
};

// Assigns non-overlapping local symbol intervals `[base_symbol, base_symbol +
// stride)` in fixed
// `(unit_index, is_synthesized, decl_index)` order for all eligible functions
// in `unit_order`.
auto PlanBodyTasks(const Program& program, const std::vector<size_t>& unitOrder, int32_t initialBaseSymbol,
                   int32_t symbolStride = static_cast<int32_t>(1U << 16U), bool includeSynthesized = true)
    -> std::expected<std::vector<BodyTaskKey>, std::string>;

} // namespace Agni
