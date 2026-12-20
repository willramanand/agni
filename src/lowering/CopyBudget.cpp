#include "lowering/CopyBudget.hpp"
#include <cstddef>
#include <optional>
#include "model/Function.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"

namespace Agni::Lowering
{
namespace
{
struct CopyCost
{
    std::size_t m_Bytes;
    std::size_t m_MaxDepth;
    bool m_Explicit;
    bool m_Hot;
};

// Required definitions bypass all limits. Tiny copies still obey the depth
// limit. Only the first edge from a loop may use the larger loop threshold.
[[nodiscard]]
auto OptionalCost(const Partition& partition, const Function& function, std::size_t unit, bool loopHot,
                  std::size_t depth) -> std::optional<CopyCost>
{
    if (function.m_Instance
            ? !partition.instances_owned
            : unit < partition.unit_buckets.size() && !CguVisible(partition, function, partition.unit_buckets[unit]))
    {
        return std::nullopt;
    }
    const auto& budget = partition.cross_unit_budget;
    const auto k_Origin = unit < partition.unit_origins.size() ? partition.unit_origins[unit] : CopyOrigin::kRoot;
    const auto k_Bytes = FunctionSourceBytes(function);
    const bool k_Explicit = function.m_InlineHint == "inline";
    const bool k_Hot = k_Explicit || (loopHot && depth == 0 && k_Bytes > budget.CalleeMaxBytes(k_Origin));
    return CopyCost{k_Bytes, budget.MaxDepth(k_Origin), k_Explicit, k_Hot};
}
} // namespace

auto CopyBudget::Exceeded(const Function& function, std::size_t unit, bool loopHot, std::size_t depth) const -> bool
{
    const auto k_Cost = OptionalCost(m_Partition, function, unit, loopHot, depth);
    if (!k_Cost)
    {
        return false;
    }
    if (!k_Cost->m_Explicit && depth >= k_Cost->m_MaxDepth)
    {
        return true;
    }
    const auto& budget = m_Partition.cross_unit_budget;
    if (k_Cost->m_Bytes <= budget.tiny_callee_max_bytes)
    {
        return false;
    }
    const auto& pool = k_Cost->m_Hot ? m_Hot : m_Plain;
    const auto k_Clones = k_Cost->m_Hot ? budget.hot_max_clones_per_cgu : budget.max_clones_per_cgu;
    const auto k_Bytes = k_Cost->m_Hot ? budget.hot_max_bytes_per_cgu : budget.max_bytes_per_cgu;
    return pool.m_Clones >= k_Clones || pool.m_Bytes + k_Cost->m_Bytes > k_Bytes;
}

void CopyBudget::Record(const CguFunction& imported, bool loopHot, std::size_t depth)
{
    const auto k_Cost = OptionalCost(m_Partition, *imported.function, imported.unit, loopHot, depth);
    if (k_Cost && k_Cost->m_Bytes > m_Partition.cross_unit_budget.tiny_callee_max_bytes)
    {
        auto& pool = k_Cost->m_Hot ? m_Hot : m_Plain;
        ++pool.m_Clones;
        pool.m_Bytes += k_Cost->m_Bytes;
    }
}
} // namespace Agni::Lowering
