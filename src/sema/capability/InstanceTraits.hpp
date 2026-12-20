#pragma once

#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Type.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace Agni::CapabilityDetail
{

inline constexpr size_t k_SolverProps = k_CapPropCount;

constexpr auto IsUniversalProp(CapProp prop) noexcept -> bool
{
    switch (prop)
    {
    case CapProp::Copyable:
    case CapProp::Share:
    case CapProp::Transfer:
    case CapProp::ReloadSafe:
    case CapProp::Plain:
    case CapProp::ZeroValid:
        return true;
    case CapProp::Cleanup:
    case CapProp::Results:
    case CapProp::Linear:
    case CapProp::ReleasedLinear:
    case CapProp::Interior:
    case CapProp::Borrows:
    case CapProp::MutableBorrows:
    case CapProp::LoanDrop:
    case CapProp::NullableZeroValid:
    case CapProp::LinearRoot:
    case CapProp::Count:
        return false;
    }
}

template <typename Item, typename Visit>
void EachField(const Item& item, const Visit& visit)
{
    if constexpr (requires { item.m_Fields; })
    {
        for (const auto& field : item.m_Fields)
        {
            visit(field.m_Type);
        }
    }
    else
    {
        for (const auto& variant : item.m_Variants)
        {
            for (const auto& field : variant.m_Fields)
            {
                visit(field.m_Type);
            }
        }
    }
}

template <typename Item>
auto IsViewType(const Item& item) -> bool
{
    if constexpr (requires { item.m_RefStruct; })
    {
        return item.m_RefStruct;
    }
    else
    {
        return item.m_RefEnum;
    }
}

template <typename Item>
auto IsMetaDescriptor(const Item& item) -> bool
{
    if constexpr (requires { item.m_Fields; })
    {
        const auto* root = item.m_InstanceOf ? item.m_InstanceOf : &item;
        const std::string_view k_N = root->m_Type.m_Name.Str();
        return k_N == "std.meta.Field" || k_N == "std.meta.Variant" || k_N == "std.meta.Type" ||
               k_N == "std.meta.Method";
    }
    return false;
}

template <typename Item>
auto RootDecl(const Item& item) -> const Item*
{
    return item.m_InstanceOf ? item.m_InstanceOf : &item;
}

template <typename Decl>
auto IsTupleDecl(const Decl& decl) -> bool
{
    if constexpr (requires { decl.m_Tuple; })
    {
        return decl.m_Tuple;
    }
    return false;
}

// Visit every (writer_traits*, target_prop) read when computing `prop` of `type`.
// Leaf rules match Caps::combine in model/type.h.
template <typename OnNominal, typename OnParam>
void WalkTypeProp(const Type& type, CapProp prop, OnNominal&& onNominal, OnParam&& onParam)
{
    switch (CapLeafRule(type.m_Form))
    {
    case CapLeafRule::Nominal:
        onNominal(type, prop);
        return;
    case CapLeafRule::Parameter:
        onParam(type, prop);
        return;
    case CapLeafRule::RawPointer:
    case CapLeafRule::FnPointer:
    case CapLeafRule::Interface:
        return;
    case CapLeafRule::SharedRef:
        if (type.m_Element && prop == CapProp::MutableBorrows)
        {
            WalkTypeProp(*type.m_Element, prop, onNominal, onParam);
        }
        if (type.m_Element && type.m_Element->m_Form != Type::Form::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer))
        {
            WalkTypeProp(*type.m_Element, CapProp::Share, onNominal, onParam);
        }
        return;
    case CapLeafRule::MutRef:
        if (type.m_Element && type.m_Element->m_Form != Type::Form::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer))
        {
            WalkTypeProp(*type.m_Element, prop, onNominal, onParam);
        }
        return;
    case CapLeafRule::Owner:
        if (!type.m_Element)
        {
            return;
        }
        if (prop == CapProp::Copyable || prop == CapProp::Cleanup || prop == CapProp::Plain ||
            prop == CapProp::ZeroValid || prop == CapProp::NullableZeroValid)
        {
            return;
        }
        if (type.m_Element->m_Form == Type::Form::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer || prop == CapProp::ReloadSafe))
        {
            return;
        }
        WalkTypeProp(*type.m_Element, prop, onNominal, onParam);
        return;
    case CapLeafRule::Optional:
        if (!type.m_Element || prop == CapProp::Plain || prop == CapProp::NullableZeroValid)
        {
            return;
        }
        WalkTypeProp(*type.m_Element, prop == CapProp::ZeroValid ? CapProp::NullableZeroValid : prop, onNominal,
                     onParam);
        return;
    case CapLeafRule::Array:
        if (!type.m_Element || prop == CapProp::NullableZeroValid)
        {
            return;
        }
        if ((prop == CapProp::Plain || prop == CapProp::ZeroValid) && type.m_Length == Type::k_Unsized)
        {
            return;
        }
        WalkTypeProp(*type.m_Element, prop, onNominal, onParam);
        return;
    case CapLeafRule::Result:
        if (prop == CapProp::Results || prop == CapProp::Plain || prop == CapProp::ZeroValid ||
            prop == CapProp::NullableZeroValid)
        {
            return;
        }
        if (type.m_Element)
        {
            WalkTypeProp(*type.m_Element, prop, onNominal, onParam);
        }
        if (type.m_Error)
        {
            WalkTypeProp(*type.m_Error, prop, onNominal, onParam);
        }
        return;
    case CapLeafRule::Tuple:
        if (prop == CapProp::Plain || prop == CapProp::ZeroValid || prop == CapProp::NullableZeroValid ||
            prop == CapProp::LoanDrop)
        {
            return;
        }
        if (type.m_Params)
        {
            for (const auto& elem : *type.m_Params)
            {
                WalkTypeProp(elem, prop, onNominal, onParam);
            }
        }
        return;
    }
}

auto DropFnReleases(const TypeTraits& traits, const Type& field) -> bool;

auto DeriveLinearRoot(const Structure& instance, bool declaredLinear) -> bool;
auto DeriveLinearRoot(const Enumeration& instance, bool declaredLinear) -> bool;

auto OverrideSatisfied(const std::vector<uint8_t>& needs, const std::vector<Type>& args) -> bool;

void ApplyInstanceOverrides(TypeTraits& traits, const Structure& templateStruct);

void SettleTraitsDirect(TypeTraits& traits, const Structure& item, bool interior, bool noPadding,
                        bool strictPromises = false);
void SettleTraitsDirect(TypeTraits& traits, const Enumeration& item, bool interior, bool noPadding,
                        bool strictPromises = false);

void SettleInstanceTraitsImpl(const Structure& instance, TypeTraits& traits, bool noPadding, bool strictPromises);
void SettleInstanceTraitsImpl(const Enumeration& instance, TypeTraits& traits, bool noPadding, bool strictPromises);

auto GetTraitProp(const TypeTraits& t, CapProp prop) noexcept -> bool;
void SetTraitProp(TypeTraits& t, CapProp prop, bool value) noexcept;

void SeedItem(Structure& item, bool interior, bool noPadding);
void SeedItem(Enumeration& item, bool interior, bool noPadding);

auto EvaluateProp(Structure& item, CapProp prop, bool interior, bool noPadding, bool strictPromises) -> bool;
auto EvaluateProp(Enumeration& item, CapProp prop, bool interior, bool noPadding, bool strictPromises) -> bool;

auto TypeHoldsStructuralMarker(const Type& rootType, CapProp prop, const std::vector<GenericParam>& generics,
                               const std::vector<uint8_t>& needs, std::string_view selfName) -> bool;

auto MarkerOverrideIsRedundantImpl(const Structure& item, CapProp prop) -> bool;
auto MarkerOverrideIsRedundantImpl(const Enumeration& item, CapProp prop) -> bool;

} // namespace Agni::CapabilityDetail
