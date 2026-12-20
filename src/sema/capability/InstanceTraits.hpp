#pragma once

#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Type.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace Agni::capability_detail {

inline constexpr size_t kSolverProps = k_CapPropCount;

constexpr bool is_universal_prop(CapProp prop) noexcept {
    switch (prop) {
    case CapProp::Copyable:
    case CapProp::Share:
    case CapProp::Transfer:
    case CapProp::ReloadSafe:
    case CapProp::Plain:
    case CapProp::ZeroValid:
        return true;
    default:
        return false;
    }
}

template <typename Item, typename Visit> void each_field(const Item& item, const Visit& visit) {
    if constexpr (requires { item.m_Fields; }) {
        for (const auto& field : item.m_Fields) {
            visit(field.m_Type);
        }
    } else {
        for (const auto& variant : item.m_Variants) {
            for (const auto& field : variant.m_Fields) {
                visit(field.m_Type);
            }
        }
    }
}

template <typename Item> bool is_view_type(const Item& item) {
    if constexpr (requires { item.m_RefStruct; }) {
        return item.m_RefStruct;
    } else {
        return item.m_RefEnum;
    }
}

template <typename Item> bool is_meta_descriptor(const Item& item) {
    if constexpr (requires { item.m_Fields; }) {
        const auto* root = item.m_InstanceOf ? item.m_InstanceOf : &item;
        const std::string_view n = root->m_Type.m_Name.Str();
        return n == "std.meta.Field" || n == "std.meta.Variant" || n == "std.meta.Type" ||
               n == "std.meta.Method";
    }
    return false;
}

template <typename Item> const Item* root_decl(const Item& item) {
    return item.m_InstanceOf ? item.m_InstanceOf : &item;
}

template <typename Decl> bool is_tuple_decl(const Decl& decl) {
    if constexpr (requires { decl.m_Tuple; }) {
        return decl.m_Tuple;
    }
    return false;
}

// Visit every (writer_traits*, target_prop) read when computing `prop` of `type`.
// Leaf rules match Caps::combine in model/type.h.
template <typename OnNominal, typename OnParam>
void walk_type_prop(const Type& type, CapProp prop, OnNominal&& on_nominal, OnParam&& on_param) {
    switch (CapLeafRule(type.m_Form)) {
    case CapLeafRule::Nominal:
        on_nominal(type, prop);
        return;
    case CapLeafRule::Parameter:
        on_param(type, prop);
        return;
    case CapLeafRule::RawPointer:
    case CapLeafRule::FnPointer:
    case CapLeafRule::Interface:
        return;
    case CapLeafRule::SharedRef:
        if (type.m_Element && prop == CapProp::MutableBorrows) {
            walk_type_prop(*type.m_Element, prop, on_nominal, on_param);
        }
        if (type.m_Element && type.m_Element->m_Form != Type::Form::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer)) {
            walk_type_prop(*type.m_Element, CapProp::Share, on_nominal, on_param);
        }
        return;
    case CapLeafRule::MutRef:
        if (type.m_Element && type.m_Element->m_Form != Type::Form::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer)) {
            walk_type_prop(*type.m_Element, prop, on_nominal, on_param);
        }
        return;
    case CapLeafRule::Owner:
        if (!type.m_Element) {
            return;
        }
        if (prop == CapProp::Copyable || prop == CapProp::Cleanup || prop == CapProp::Plain ||
            prop == CapProp::ZeroValid || prop == CapProp::NullableZeroValid) {
            return;
        }
        if (type.m_Element->m_Form == Type::Form::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer || prop == CapProp::ReloadSafe)) {
            return;
        }
        walk_type_prop(*type.m_Element, prop, on_nominal, on_param);
        return;
    case CapLeafRule::Optional:
        if (!type.m_Element || prop == CapProp::Plain || prop == CapProp::NullableZeroValid) {
            return;
        }
        walk_type_prop(*type.m_Element,
                       prop == CapProp::ZeroValid ? CapProp::NullableZeroValid : prop, on_nominal,
                       on_param);
        return;
    case CapLeafRule::Array:
        if (!type.m_Element || prop == CapProp::NullableZeroValid) {
            return;
        }
        if ((prop == CapProp::Plain || prop == CapProp::ZeroValid) &&
            type.m_Length == Type::k_Unsized) {
            return;
        }
        walk_type_prop(*type.m_Element, prop, on_nominal, on_param);
        return;
    case CapLeafRule::Result:
        if (prop == CapProp::Results || prop == CapProp::Plain || prop == CapProp::ZeroValid ||
            prop == CapProp::NullableZeroValid) {
            return;
        }
        if (type.m_Element) {
            walk_type_prop(*type.m_Element, prop, on_nominal, on_param);
        }
        if (type.m_Error) {
            walk_type_prop(*type.m_Error, prop, on_nominal, on_param);
        }
        return;
    case CapLeafRule::Tuple:
        if (prop == CapProp::Plain || prop == CapProp::ZeroValid ||
            prop == CapProp::NullableZeroValid || prop == CapProp::LoanDrop) {
            return;
        }
        if (type.m_Params) {
            for (const auto& elem : *type.m_Params) {
                walk_type_prop(elem, prop, on_nominal, on_param);
            }
        }
        return;
    }
}

bool drop_fn_releases(const TypeTraits& traits, const Type& field);

bool derive_linear_root(const Structure& instance, bool declared_linear);
bool derive_linear_root(const Enumeration& instance, bool declared_linear);

bool override_satisfied(const std::vector<uint8_t>& needs, const std::vector<Type>& args);

void apply_instance_overrides(TypeTraits& traits, const Structure& template_struct);

void settle_traits_direct(TypeTraits& traits, const Structure& item, bool interior, bool no_padding,
                          bool strict_promises = false);
void settle_traits_direct(TypeTraits& traits, const Enumeration& item, bool interior,
                          bool no_padding, bool strict_promises = false);

void settle_instance_traits_impl(const Structure& instance, TypeTraits& traits, bool no_padding,
                                 bool strict_promises);
void settle_instance_traits_impl(const Enumeration& instance, TypeTraits& traits, bool no_padding,
                                 bool strict_promises);

bool get_trait_prop(const TypeTraits& t, CapProp prop) noexcept;
void set_trait_prop(TypeTraits& t, CapProp prop, bool value) noexcept;

void seed_item(Structure& item, bool interior, bool no_padding);
void seed_item(Enumeration& item, bool interior, bool no_padding);

bool evaluate_prop(Structure& item, CapProp prop, bool interior, bool no_padding,
                   bool strict_promises);
bool evaluate_prop(Enumeration& item, CapProp prop, bool interior, bool no_padding,
                   bool strict_promises);

bool type_holds_structural_marker(const Type& root_type, CapProp prop,
                                  const std::vector<GenericParam>& generics,
                                  const std::vector<uint8_t>& needs, std::string_view self_name);

bool marker_override_is_redundant_impl(const Structure& item, CapProp prop);
bool marker_override_is_redundant_impl(const Enumeration& item, CapProp prop);

} // namespace Agni::capability_detail
