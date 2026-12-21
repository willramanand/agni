#include "sema/inference/SlotIndex.hpp"

#include <cstddef>
#include <optional>
#include <vector>

#include "model/Function.hpp"
#include "model/GenericParam.hpp"

namespace Agni
{

auto IsSyntheticFnSlot(const GenericParam& param) noexcept -> bool
{
    return param.m_Name.starts_with("$Fn");
}

auto BuildGenericSlotPlan(const Function& f, bool onType) -> GenericSlotPlan
{
    GenericSlotPlan plan;
    const size_t k_Total = f.m_Generics.size();
    const size_t k_Owner = f.m_OwnerGenerics <= k_Total ? f.m_OwnerGenerics : k_Total;
    if (onType)
    {
        plan.m_FirstSlot = 0;
        plan.m_AllCount = k_Owner;
        plan.m_VisibleCount = k_Owner;
        plan.m_VisibleSlots.reserve(k_Owner);
        for (size_t gi = 0; gi < k_Owner; ++gi)
        {
            plan.m_VisibleSlots.push_back(gi);
        }
        return plan;
    }

    plan.m_FirstSlot = k_Owner;
    plan.m_AllCount = k_Total - k_Owner;
    plan.m_VisibleSlots.reserve(plan.m_AllCount);
    for (size_t gi = k_Owner; gi < k_Total; ++gi)
    {
        if (!IsSyntheticFnSlot(f.m_Generics[gi]))
        {
            plan.m_VisibleSlots.push_back(gi);
        }
    }
    plan.m_VisibleCount = plan.m_VisibleSlots.size();
    return plan;
}

auto MapWrittenTypeArgs(const GenericSlotPlan& plan, size_t writtenCount, bool allowPrefix)
    -> std::optional<std::vector<size_t>>
{
    if (writtenCount == plan.m_AllCount)
    {
        std::vector<size_t> slots;
        slots.reserve(plan.m_AllCount);
        for (size_t offset = 0; offset < plan.m_AllCount; ++offset)
        {
            slots.push_back(plan.m_FirstSlot + offset);
        }
        return slots;
    }
    if (writtenCount == plan.m_VisibleCount)
    {
        return plan.m_VisibleSlots;
    }
    if (allowPrefix && writtenCount < plan.m_VisibleCount)
    {
        return std::vector<size_t>(plan.m_VisibleSlots.begin(),
                                   plan.m_VisibleSlots.begin() + static_cast<std::ptrdiff_t>(writtenCount));
    }
    return std::nullopt;
}

} // namespace Agni
