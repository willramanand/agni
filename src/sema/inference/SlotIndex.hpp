#pragma once

#include <cstddef>
#include <optional>
#include <vector>

namespace Agni
{

struct Function;
struct GenericParam;

// Authoritative user-visible generic slot indexing, hiding synthetic `$Fn*` slots.
struct GenericSlotPlan
{
    size_t m_FirstSlot = 0;
    size_t m_VisibleCount = 0;
    size_t m_AllCount = 0;
    std::vector<size_t> m_VisibleSlots;
};

[[nodiscard]]
auto IsSyntheticFnSlot(const GenericParam& param) noexcept -> bool;

[[nodiscard]]
auto BuildGenericSlotPlan(const Function& f, bool onType) -> GenericSlotPlan;

// Maps `writtenCount` user-written type arguments to slots in `f.m_Generics`.
// Exact match when `allowPrefix == false`; prefix match of visible slots when `allowPrefix == true`.
[[nodiscard]]
auto MapWrittenTypeArgs(const GenericSlotPlan& plan, size_t writtenCount, bool allowPrefix)
    -> std::optional<std::vector<size_t>>;

} // namespace Agni
