#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

// Compact, worker-local provenance model for inference diagnostics (§8.4).
enum class EvidenceKind : uint8_t
{
    ExplicitTypeArg,
    Receiver,
    ExpectedResult,
    Argument,
    ClosureSignature,
    NumericLiteral,
    GenericDefault,
    NumericFallback,
    Projection
};

struct EvidenceOrigin
{
    EvidenceKind m_Kind = EvidenceKind::Argument;
    Span m_Span{};
    std::string m_Label;
    size_t m_ArgIndex = 0;
    bool m_HasArgIndex = false;
};

struct SlotEvidence
{
    std::string m_ParamName;
    std::optional<Type> m_Type;
    EvidenceOrigin m_Origin{};
    bool m_IsConst = false;
};

struct TypeConflict
{
    std::string m_ParamName;
    Type m_First;
    EvidenceOrigin m_FirstOrigin{};
    Type m_Second;
    EvidenceOrigin m_SecondOrigin{};
};

struct InferenceEvidence
{
    std::string m_SubjectName;
    Span m_Site{};
    std::vector<SlotEvidence> m_Slots;
    std::optional<TypeConflict> m_Conflict;
    bool m_BudgetExceeded = false;
    bool m_HasUnnamedInitializerArg = false;
    std::string m_BudgetDetail;

    void RecordSlot(size_t slotIndex, std::string paramName, const Type& type, const EvidenceOrigin& origin,
                    bool isConst = false)
    {
        if (slotIndex >= m_Slots.size())
        {
            m_Slots.resize(slotIndex + 1);
        }
        SlotEvidence& entry = m_Slots[slotIndex];
        if (!entry.m_Type)
        {
            entry.m_ParamName = std::move(paramName);
            entry.m_Type = type;
            entry.m_Origin = origin;
            entry.m_IsConst = isConst;
        }
    }

    [[nodiscard]]
    auto SlotOrigin(size_t slotIndex) const noexcept -> const EvidenceOrigin*
    {
        if (slotIndex < m_Slots.size() && m_Slots[slotIndex].m_Type)
        {
            return &m_Slots[slotIndex].m_Origin;
        }
        return nullptr;
    }

    [[nodiscard]]
    auto FindSlot(std::string_view paramName) const noexcept -> const SlotEvidence*
    {
        for (const auto& entry : m_Slots)
        {
            if (entry.m_ParamName == paramName)
            {
                return &entry;
            }
        }
        return nullptr;
    }

    void RecordConflict(std::string paramName, const Type& first, const EvidenceOrigin& firstOrigin, const Type& second,
                        const EvidenceOrigin& secondOrigin)
    {
        if (!m_Conflict)
        {
            m_Conflict = TypeConflict{std::move(paramName), first, firstOrigin, second, secondOrigin};
        }
    }

    void RecordBudgetExceeded(std::string detail)
    {
        if (!m_BudgetExceeded)
        {
            m_BudgetExceeded = true;
            m_BudgetDetail = std::move(detail);
        }
    }
};

} // namespace Agni
