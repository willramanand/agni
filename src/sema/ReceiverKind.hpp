#pragma once

#include <cstdint>
#include <vector>

#include "model/Function.hpp"
#include "model/Type.hpp"

namespace Agni
{

enum class ReceiverMode : uint8_t
{
    None,
    Shared,
    Mutable,
    ByValue,
    Owner,
    FieldView,
};

[[nodiscard]] inline auto HasSelfParameter(const std::vector<Parameter>& params) noexcept -> bool
{
    return !params.empty() && params[0].m_Name == "self";
}

[[nodiscard]] inline auto IsByValueSelfParameter(const std::vector<Parameter>& params) noexcept -> bool
{
    return HasSelfParameter(params) && !params[0].m_Type.Reference() &&
           params[0].m_Type.m_Form != Type::Form::Owner;
}

[[nodiscard]] inline auto ClassifyReceiverMode(const std::vector<Parameter>& params, bool hasFieldView) noexcept
    -> ReceiverMode
{
    if (!HasSelfParameter(params))
    {
        return ReceiverMode::None;
    }
    if (hasFieldView)
    {
        return ReceiverMode::FieldView;
    }
    const auto k_Form = params[0].m_Type.m_Form;
    if (k_Form == Type::Form::SharedReference)
    {
        return ReceiverMode::Shared;
    }
    if (k_Form == Type::Form::MutableReference)
    {
        return ReceiverMode::Mutable;
    }
    if (k_Form == Type::Form::Owner)
    {
        return ReceiverMode::Owner;
    }
    return ReceiverMode::ByValue;
}

[[nodiscard]] inline auto ClassifyFunctionReceiver(const Function& f) noexcept -> ReceiverMode
{
    const bool k_HasFieldView =
        f.m_ExportedReceiverView.m_Active || f.m_InferredReceiverView.m_Active || !f.m_ReceiverViewEntries.empty();
    return ClassifyReceiverMode(f.m_Parameters, k_HasFieldView);
}

[[nodiscard]] inline auto StripReceiverIndirection(Type t) -> Type
{
    if ((t.Reference() || t.m_Form == Type::Form::Owner) && t.m_Element)
    {
        return *t.m_Element;
    }
    return t;
}

[[nodiscard]] inline auto StripAllReceiverIndirection(Type t) -> Type
{
    while (t.Reference() && t.m_Element)
    {
        t = *t.m_Element;
    }
    return t;
}

} // namespace Agni
