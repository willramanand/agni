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
    if constexpr (requires { item.fields; }) {
        for (const auto& field : item.fields) {
            visit(field.type);
        }
    } else {
        for (const auto& variant : item.variants) {
            for (const auto& field : variant.fields) {
                visit(field.type);
            }
        }
    }
}

template <typename Item> bool is_view_type(const Item& item) {
    if constexpr (requires { item.ref_struct; }) {
        return item.ref_struct;
    } else {
        return item.ref_enum;
    }
}

template <typename Item> bool is_meta_descriptor(const Item& item) {
    if constexpr (requires { item.fields; }) {
        const auto* root = item.instance_of ? item.instance_of : &item;
        const std::string_view n = root->type.name.str();
        return n == "std.meta.Field" || n == "std.meta.Variant" || n == "std.meta.Type" ||
               n == "std.meta.Method";
    }
    return false;
}

template <typename Item> const Item* root_decl(const Item& item) {
    return item.instance_of ? item.instance_of : &item;
}

template <typename Decl> bool is_tuple_decl(const Decl& decl) {
    if constexpr (requires { decl.tuple; }) {
        return decl.tuple;
    }
    return false;
}

// Visit every (writer_traits*, target_prop) read when computing `prop` of `type`.
// Leaf rules match Caps::combine in model/type.h.
template <typename OnNominal, typename OnParam>
void walk_type_prop(const Type& type, CapProp prop, OnNominal&& on_nominal, OnParam&& on_param) {
    switch (cap_leaf_rule(type.form)) {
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
        if (type.element && prop == CapProp::MutableBorrows) {
            walk_type_prop(*type.element, prop, on_nominal, on_param);
        }
        if (type.element && type.element->form != Type::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer)) {
            walk_type_prop(*type.element, CapProp::Share, on_nominal, on_param);
        }
        return;
    case CapLeafRule::MutRef:
        if (type.element && type.element->form != Type::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer)) {
            walk_type_prop(*type.element, prop, on_nominal, on_param);
        }
        return;
    case CapLeafRule::Owner:
        if (!type.element) {
            return;
        }
        if (prop == CapProp::Copyable || prop == CapProp::Cleanup || prop == CapProp::Plain ||
            prop == CapProp::ZeroValid || prop == CapProp::NullableZeroValid) {
            return;
        }
        if (type.element->form == Type::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer || prop == CapProp::ReloadSafe)) {
            return;
        }
        walk_type_prop(*type.element, prop, on_nominal, on_param);
        return;
    case CapLeafRule::Optional:
        if (!type.element || prop == CapProp::Plain || prop == CapProp::NullableZeroValid) {
            return;
        }
        walk_type_prop(*type.element,
                       prop == CapProp::ZeroValid ? CapProp::NullableZeroValid : prop, on_nominal,
                       on_param);
        return;
    case CapLeafRule::Array:
        if (!type.element || prop == CapProp::NullableZeroValid) {
            return;
        }
        if ((prop == CapProp::Plain || prop == CapProp::ZeroValid) &&
            type.length == Type::unsized) {
            return;
        }
        walk_type_prop(*type.element, prop, on_nominal, on_param);
        return;
    case CapLeafRule::Result:
        if (prop == CapProp::Results || prop == CapProp::Plain || prop == CapProp::ZeroValid ||
            prop == CapProp::NullableZeroValid) {
            return;
        }
        if (type.element) {
            walk_type_prop(*type.element, prop, on_nominal, on_param);
        }
        if (type.error) {
            walk_type_prop(*type.error, prop, on_nominal, on_param);
        }
        return;
    case CapLeafRule::Tuple:
        if (prop == CapProp::Plain || prop == CapProp::ZeroValid ||
            prop == CapProp::NullableZeroValid || prop == CapProp::LoanDrop) {
            return;
        }
        if (type.params) {
            for (const auto& elem : *type.params) {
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
