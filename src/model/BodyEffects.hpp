#pragma once

#include <bitset>
#include <cstddef>
#include <string>
#include <vector>

namespace Agni
{

// L4.1 observations are per build. They never enter the wire format or decide
// eligibility.
enum class SummaryEffect
{
    TypeInstance,
    Tuple,
    ResultShape,
    DynamicCall,
    GenericCall,
    Closure,
    AsyncOperation,
    AsyncPoll,
    OperationPoll,
    WriteInstance,
    Diagnostic,
    Registry,
    BorrowDiagnostic,
    Count
};
struct BodyEffects
{
    std::bitset<static_cast<size_t>(SummaryEffect::Count)> m_Kinds;
    SummaryEffect m_First = SummaryEffect::Count;
    void Add(SummaryEffect kind)
    {
        if (m_Kinds.none())
        {
            m_First = kind;
        }
        m_Kinds.set(static_cast<size_t>(kind));
    }
};

constexpr size_t k_SummaryEffectLimit = size_t{1} << 20u;    // L4.2: max fx records per unit
constexpr size_t k_SummaryEffectArgLimit = size_t{1} << 12u; // L4.2: max args per fx record
constexpr size_t k_SummaryEffectStrLimit = size_t{1} << 16u; // L4.2: max string/key bytes per field
constexpr size_t k_SummaryEffectDepthLimit = 32;             // L4.2: max bracket nesting depth
struct RecordedEffect
{
    SummaryEffect m_Kind{};
    std::string m_Primary;
    std::string m_Member;
    std::vector<std::string> m_Args;
    auto operator==(const RecordedEffect&) const -> bool = default;
};

auto ValidateRecordedEffect(const RecordedEffect& effect) -> bool;

} // namespace Agni
