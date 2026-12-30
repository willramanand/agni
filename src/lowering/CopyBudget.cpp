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
    bool m_Closure;
};

// Required definitions bypass all limits. Tiny copies still obey the depth
// limit. Only the first edge from a loop may use the larger loop threshold.
[[nodiscard]]
auto OptionalCost(const Partition& partition, const Function& function, std::size_t unit, bool loopHot,
                  std::size_t depth) -> std::optional<CopyCost>
{
    if (function.m_Instance
            ? !partition.m_InstancesOwned
            : unit < partition.m_UnitBuckets.size() && !CguVisible(partition, function, partition.m_UnitBuckets[unit]))
    {
        return std::nullopt;
    }
    const auto& budget = partition.m_CrossUnitBudget;
    const auto k_Origin = unit < partition.m_UnitOrigins.size() ? partition.m_UnitOrigins[unit] : CopyOrigin::Root;
    const auto k_Bytes = FunctionSourceBytes(function);
    const bool k_Explicit = function.m_InlineHint == "inline" || function.m_InlineHint == "always";
    const bool k_Hot = k_Explicit || (loopHot && depth == 0 && k_Bytes > budget.CalleeMaxBytes(k_Origin));
    const bool k_Closure = !k_Hot && function.m_InlineHint != "noinline" &&
                           (function.m_Closure || IsClosureSpecialized(partition, function));
    return CopyCost{k_Bytes, budget.MaxDepth(k_Origin), k_Explicit, k_Hot, k_Closure};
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
    const auto& budget = m_Partition.m_CrossUnitBudget;
    if (k_Cost->m_Bytes <= budget.m_TinyCalleeMaxBytes || k_Cost->m_Closure)
    {
        return false;
    }
    const auto& pool = k_Cost->m_Hot ? m_Hot : m_Plain;
    const auto k_Clones = k_Cost->m_Hot ? budget.m_HotMaxClonesPerCgu : budget.m_MaxClonesPerCgu;
    const auto k_Bytes = k_Cost->m_Hot ? budget.m_HotMaxBytesPerCgu : budget.m_MaxBytesPerCgu;
    return pool.m_Clones >= k_Clones || pool.m_Bytes + k_Cost->m_Bytes > k_Bytes;
}

void CopyBudget::Record(const CguFunction& imported, bool loopHot, std::size_t depth)
{
    const auto k_Cost = OptionalCost(m_Partition, *imported.m_Function, imported.m_Unit, loopHot, depth);
    if (k_Cost && k_Cost->m_Bytes > m_Partition.m_CrossUnitBudget.m_TinyCalleeMaxBytes && !k_Cost->m_Closure)
    {
        auto& pool = k_Cost->m_Hot ? m_Hot : m_Plain;
        ++pool.m_Clones;
        pool.m_Bytes += k_Cost->m_Bytes;
    }
}
} // namespace Agni::Lowering
