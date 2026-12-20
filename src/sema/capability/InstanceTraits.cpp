#include "sema/capability/InstanceTraits.hpp"

#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni::capability_detail {

// RF2.d.6 F-044 (D1092): a struct with a `drop fn` does not inherit linearity from an optional
// field (`cmd: Cmd?`).
bool drop_fn_releases(const TypeTraits& traits, const Type& field) {
    return traits.m_Destructor && !traits.m_Enumeration && field.m_Form == Type::Form::Optional;
}

bool override_satisfied(const std::vector<uint8_t>& needs, const std::vector<Type>& args) {
    static constexpr std::pair<CapProp, uint8_t> table[] = {
        {CapProp::Share, k_MarkerNeedShare},
        {CapProp::Transfer, k_MarkerNeedTransfer},
        {CapProp::ReloadSafe, k_MarkerNeedReloadSafe},
        {CapProp::Copyable, k_MarkerNeedCopy},
        {CapProp::Plain, k_MarkerNeedPlain},
    };
    for (size_t i = 0; i < needs.size() && i < args.size(); ++i) {
        if (needs[i] == 0) {
            continue;
        }
        const Caps arg_caps = args[i].Caps();
        for (const auto& [req_prop, bit] : table) {
            if ((needs[i] & bit) && !arg_caps.Get(req_prop)) {
                return false;
            }
        }
    }
    return true;
}

void apply_instance_overrides(TypeTraits& traits, const Structure& template_struct) {
    if (template_struct.m_ClosureOnce) {
        traits.m_Copyable = false;
    }
    if (template_struct.m_Closure) {
        traits.m_ReloadSafe = false;
        traits.m_Plain = false;
        traits.m_ZeroValid = false;
    }
    if (template_struct.m_AsyncFn) {
        traits.m_Copyable = false;
        traits.m_Cleanup = true;
        traits.m_ReleasedLinear = true;
        traits.m_LinearRoot = false;
        traits.m_Linear = false;
        traits.m_Plain = false;
        traits.m_ZeroValid = false;
    }
}

bool get_trait_prop(const TypeTraits& t, CapProp prop) noexcept {
    switch (prop) {
    case CapProp::Copyable:
        return t.m_Copyable;
    case CapProp::Cleanup:
        return t.m_Cleanup;
    case CapProp::Results:
        return t.m_Results;
    case CapProp::Linear:
        return t.m_Linear;
    case CapProp::ReleasedLinear:
        return t.m_ReleasedLinear;
    case CapProp::Interior:
        return t.m_Interior;
    case CapProp::Borrows:
        return t.m_Borrows;
    case CapProp::MutableBorrows:
        return t.m_MutableBorrows;
    case CapProp::LoanDrop:
        return t.m_LoanDrop;
    case CapProp::Share:
        return t.m_Share;
    case CapProp::Transfer:
        return t.m_Transfer;
    case CapProp::ReloadSafe:
        return t.m_ReloadSafe;
    case CapProp::Plain:
        return t.m_Plain;
    case CapProp::ZeroValid:
        return t.m_ZeroValid;
    case CapProp::LinearRoot:
        return t.m_LinearRoot;
    case CapProp::NullableZeroValid:
    case CapProp::Count:
        return false;
    }
    return false;
}

void set_trait_prop(TypeTraits& t, CapProp prop, bool value) noexcept {
    switch (prop) {
    case CapProp::Copyable:
        t.m_Copyable = value;
        return;
    case CapProp::Cleanup:
        t.m_Cleanup = value;
        return;
    case CapProp::Results:
        t.m_Results = value;
        return;
    case CapProp::Linear:
        t.m_Linear = value;
        return;
    case CapProp::ReleasedLinear:
        t.m_ReleasedLinear = value;
        return;
    case CapProp::Interior:
        t.m_Interior = value;
        return;
    case CapProp::Borrows:
        t.m_Borrows = value;
        return;
    case CapProp::MutableBorrows:
        t.m_MutableBorrows = value;
        return;
    case CapProp::LoanDrop:
        t.m_LoanDrop = value;
        return;
    case CapProp::Share:
        t.m_Share = value;
        return;
    case CapProp::Transfer:
        t.m_Transfer = value;
        return;
    case CapProp::ReloadSafe:
        t.m_ReloadSafe = value;
        return;
    case CapProp::Plain:
        t.m_Plain = value;
        return;
    case CapProp::ZeroValid:
        t.m_ZeroValid = value;
        return;
    case CapProp::LinearRoot:
        t.m_LinearRoot = value;
        return;
    case CapProp::NullableZeroValid:
    case CapProp::Count:
        return;
    }
}

bool type_holds_structural_marker(const Type& root_type, CapProp prop,
                                  const std::vector<GenericParam>& generics,
                                  const std::vector<uint8_t>& needs, std::string_view self_name) {
    struct Entry {
        const Type* type;
        CapProp prop;
    };
    std::vector<Entry> stack{{&root_type, prop}};
    std::unordered_set<const Type*> seen_share, seen_transfer, seen_reload;
    const auto bit = prop == CapProp::Share      ? k_MarkerNeedShare
                     : prop == CapProp::Transfer ? k_MarkerNeedTransfer
                                                 : k_MarkerNeedReloadSafe;
    while (!stack.empty()) {
        const auto [t, cur_prop] = stack.back();
        stack.pop_back();
        if (!t) {
            return false;
        }
        auto& seen = cur_prop == CapProp::Share      ? seen_share
                     : cur_prop == CapProp::Transfer ? seen_transfer
                                                     : seen_reload;
        if (!seen.insert(t).second) {
            continue;
        }
        switch (CapLeafRule(t->m_Form)) {
        case CapLeafRule::Parameter: {
            bool ok = false;
            const auto b = cur_prop == CapProp::Share      ? k_MarkerNeedShare
                           : cur_prop == CapProp::Transfer ? k_MarkerNeedTransfer
                                                           : k_MarkerNeedReloadSafe;
            for (size_t i = 0; i < generics.size() && i < needs.size(); ++i) {
                if (generics[i].m_Name == t->m_Name.Str()) {
                    ok = (needs[i] & b) != 0;
                    break;
                }
            }
            if (!ok) {
                return false;
            }
            break;
        }
        case CapLeafRule::RawPointer:
        case CapLeafRule::Interface:
            return false;
        case CapLeafRule::FnPointer:
            if (cur_prop == CapProp::ReloadSafe) {
                return false;
            }
            break;
        case CapLeafRule::SharedRef:
            if (cur_prop == CapProp::ReloadSafe || !t->m_Element ||
                t->m_Element->m_Form == Type::Form::Interface) {
                return false;
            }
            stack.push_back({t->m_Element.get(), CapProp::Share});
            break;
        case CapLeafRule::MutRef:
            if (cur_prop == CapProp::ReloadSafe || !t->m_Element) {
                return false;
            }
            if (t->m_Element->m_Form == Type::Form::Interface) {
                if (cur_prop == CapProp::Transfer && t->m_Element->FnInterfaceTransfer()) {
                    return true;
                }
                return false;
            }
            stack.push_back({t->m_Element.get(), cur_prop});
            break;
        case CapLeafRule::Owner:
            if (!t->m_Element || (t->m_Element->m_Form == Type::Form::Interface &&
                                (cur_prop == CapProp::Share || cur_prop == CapProp::Transfer ||
                                 cur_prop == CapProp::ReloadSafe))) {
                return t->m_Element && cur_prop == CapProp::Transfer &&
                       t->m_Element->FnInterfaceTransfer();
            }
            stack.push_back({t->m_Element.get(), cur_prop});
            break;
        case CapLeafRule::Optional:
        case CapLeafRule::Array:
            stack.push_back({t->m_Element.get(), cur_prop});
            break;
        case CapLeafRule::Result:
            stack.push_back({t->m_Element.get(), cur_prop});
            stack.push_back({t->m_Error.get(), cur_prop});
            break;
        case CapLeafRule::Tuple:
            if (!t->m_Params) {
                return false;
            }
            for (const auto& p : *t->m_Params) {
                stack.push_back({&p, cur_prop});
            }
            break;
        case CapLeafRule::Nominal:
            if (t->m_Name == self_name) {
                break;
            }
            if (t->m_Traits && t->m_Traits->m_Parametric) {
                const std::string& nm = t->m_Name.Str();
                const auto is_identity_self_inst = [&]() {
                    if (generics.empty() || nm.size() <= self_name.size() + 2 ||
                        !nm.starts_with(self_name) || nm[self_name.size()] != '<' ||
                        nm.back() != '>') {
                        return false;
                    }
                    const std::string_view inside = std::string_view{nm}.substr(
                        self_name.size() + 1, nm.size() - self_name.size() - 2);
                    std::string cleaned;
                    cleaned.reserve(inside.size());
                    for (size_t i = 0; i < inside.size();) {
                        if (i + 1 < inside.size() && inside[i] == '@' && inside[i + 1] == '{') {
                            const size_t close = inside.find('}', i + 2);
                            if (close == std::string_view::npos) {
                                return false;
                            }
                            i = close + 1;
                            continue;
                        }
                        cleaned.push_back(inside[i++]);
                    }
                    std::string expected;
                    for (size_t i = 0; i < generics.size(); ++i) {
                        if (i) {
                            expected += ", ";
                        }
                        expected += generics[i].m_Name;
                    }
                    return cleaned == expected;
                };
                if (is_identity_self_inst()) {
                    break;
                }
                return false;
            }
            if (!t->Caps().Get(cur_prop)) {
                return false;
            }
            break;
        }
    }
    (void)bit;
    return true;
}

namespace {

template <typename Instance>
bool derive_linear_root_t(const Instance& instance, bool declared_linear) {
    if constexpr (requires { instance.m_InstanceOf->m_RefStruct; }) {
        if (instance.m_InstanceOf->m_Closure || instance.m_InstanceOf->m_AsyncFn) {
            return declared_linear;
        }
        if (instance.m_InstanceOf->m_RefStruct || instance.m_Type.m_Traits->m_NeverDrops ||
            is_meta_descriptor(*instance.m_InstanceOf)) {
            return declared_linear;
        }
    } else {
        if (instance.m_InstanceOf->m_RefEnum) {
            return declared_linear;
        }
    }
    const auto& declared = instance.m_InstanceOf->m_Generics;
    for (size_t i = 0; i < declared.size() && i < instance.m_InstanceArgs.size(); ++i) {
        if (declared[i].m_Linear && instance.m_InstanceArgs[i].ContainsLinear()) {
            return true;
        }
    }
    return declared_linear;
}

template <typename Decl> bool copy_promise_holds(const Decl& decl, const std::vector<Type>& args) {
    if (is_tuple_decl(decl) || !decl.m_PublicSymbol) {
        return true;
    }
    if (decl.m_PromisedCopy) {
        return decl.m_CopyNeeds.empty() || override_satisfied(decl.m_CopyNeeds, args);
    }
    if (decl.m_PromisedPlain) {
        return decl.m_PlainNeeds.empty() || override_satisfied(decl.m_PlainNeeds, args);
    }
    return false;
}

template <typename Decl> bool plain_promise_holds(const Decl& decl, const std::vector<Type>& args) {
    if (is_tuple_decl(decl) || !decl.m_PublicSymbol) {
        return true;
    }
    return decl.m_PromisedPlain &&
           (decl.m_PlainNeeds.empty() || override_satisfied(decl.m_PlainNeeds, args));
}

template <typename Item> bool async_marker_satisfied(const Item& item, CapProp prop) {
    if constexpr (requires { item.m_AsyncFn; }) {
        const auto* root = root_decl(item);
        const auto* fn = root->m_AsyncFn;
        if (!fn) {
            return true;
        }
        const auto policy = TaskPolicy(*fn);
        if (policy == "local" || (prop == CapProp::Share && policy == "no_share")) {
            return false;
        }
        for (size_t i = 0; i < fn->m_Parameters.size(); ++i) {
            const Type* param_type = &fn->m_Parameters[i].m_Type;
            if (item.m_InstanceOf) {
                if (!item.m_AsyncSlots.empty() && i >= item.m_AsyncSlots.size()) {
                    return false;
                }
                const size_t idx = item.m_AsyncSlots.empty() ? i : item.m_AsyncSlots[i].m_Value;
                if (idx >= item.m_Fields.size()) {
                    return false;
                }
                param_type = &item.m_Fields[idx].m_Type;
            }
            if (!param_type->Caps().Get(prop)) {
                return false;
            }
        }
        return true;
    } else {
        (void)item;
        (void)prop;
        return true;
    }
}

template <typename Item>
void settle_traits_direct_t(TypeTraits& traits, const Item& item, bool interior, bool no_padding,
                            bool strict_promises) {
    const auto* root = root_decl(item);
    bool is_closure = false;
    bool is_async = false;
    bool is_c_union = false;
    bool is_c_opaque = false;
    bool is_c_enum = false;
    bool is_enum = false;
    if constexpr (requires { item.m_Fields; }) {
        is_closure = root->m_Closure != nullptr;
        is_async = root->m_AsyncFn != nullptr;
        is_c_union = root->m_CUnion;
        is_c_opaque = root->m_COpaque;
        is_c_enum = root->m_CEnum;
    } else {
        is_enum = true;
        traits.m_Enumeration = true;
    }
    traits.m_InteriorRoot = traits.m_InteriorRoot || interior;

    auto storage = Caps::Aggregate(traits.m_Destructor, traits.m_LinearRoot);
    traits.m_Results = false;
    traits.m_Linear = traits.m_LinearRoot;
    traits.m_ReleasedLinear = false;
    traits.m_Interior = traits.m_InteriorRoot;
    traits.m_MutableBorrows = false;
    traits.m_LoanDrop = false;
    bool share = !traits.m_InteriorRoot;
    bool transfer = true;
    bool reload_safe = !traits.m_Borrows && !is_closure;
    bool plain = !is_enum && !traits.m_Parametric && !traits.m_NeverDrops && !traits.m_Destructor &&
                 !is_c_union && !is_c_opaque && !is_closure && !is_async && no_padding;
    bool zero_valid =
        !is_enum && (is_c_enum || (!traits.m_Parametric && !traits.m_NeverDrops &&
                                   !traits.m_Destructor && !is_c_opaque && !is_closure && !is_async));

    each_field(item, [&](const Type& t) {
        const Caps fc = t.Caps();
        traits.m_MutableBorrows = traits.m_MutableBorrows || fc.m_MutableBorrows;
        traits.m_LoanDrop = traits.m_LoanDrop || (!traits.m_NeverDrops && fc.m_LoanDrop);
        if (traits.m_NeverDrops) {
            storage.m_Copyable = storage.m_Copyable && fc.m_Copyable;
        } else {
            storage.m_Copyable = storage.m_Copyable && fc.m_Copyable;
            storage.m_Cleanup = storage.m_Cleanup || fc.m_Cleanup;
        }
        traits.m_Results = traits.m_Results || fc.m_Results;
        traits.m_Linear =
            traits.m_Linear || (!traits.m_NeverDrops && fc.m_Linear && !drop_fn_releases(traits, t));
        traits.m_ReleasedLinear =
            traits.m_ReleasedLinear ||
            (!traits.m_NeverDrops &&
             ((fc.m_Linear && drop_fn_releases(traits, t)) || fc.m_ReleasedLinear));
        traits.m_Interior = traits.m_Interior || fc.m_Interior;
        share = share && fc.m_Share;
        transfer = transfer && fc.m_Transfer;
        reload_safe = reload_safe && fc.m_ReloadSafe;
        plain = plain && fc.m_Plain;
        zero_valid = zero_valid && (is_c_enum || fc.m_ZeroValid);
    });

    if (root->m_NotShare || traits.m_InteriorRoot) {
        share = false;
    } else if constexpr (requires { item.m_AsyncFn; }) {
        if (root->m_AsyncFn) {
            share = async_marker_satisfied(item, CapProp::Share);
        } else if (root->m_UnsafeShare) {
            share = override_satisfied(root->m_ShareNeeds, item.m_InstanceArgs);
        }
    } else if (root->m_UnsafeShare) {
        share = override_satisfied(root->m_ShareNeeds, item.m_InstanceArgs);
    }

    if (root->m_NotTransfer) {
        transfer = false;
    } else if constexpr (requires { item.m_AsyncFn; }) {
        if (root->m_AsyncFn) {
            transfer = async_marker_satisfied(item, CapProp::Transfer);
        } else if (root->m_UnsafeTransfer) {
            transfer = override_satisfied(root->m_TransferNeeds, item.m_InstanceArgs);
        }
    } else if (root->m_UnsafeTransfer) {
        transfer = override_satisfied(root->m_TransferNeeds, item.m_InstanceArgs);
    }

    if (root->m_NotReloadSafe || traits.m_Borrows || is_closure) {
        reload_safe = false;
    } else if (root->m_UnsafeReloadSafe) {
        reload_safe = override_satisfied(root->m_ReloadSafeNeeds, item.m_InstanceArgs);
    }

    if (root->m_NotCopy) {
        storage.m_Copyable = false;
        plain = false;
    } else if (strict_promises) {
        if (!copy_promise_holds(*root, item.m_InstanceArgs)) {
            storage.m_Copyable = false;
        }
        if (!plain_promise_holds(*root, item.m_InstanceArgs)) {
            plain = false;
        }
    }

    traits.m_Copyable = storage.m_Copyable;
    traits.m_Cleanup = storage.m_Cleanup;
    traits.m_Share = share;
    traits.m_Transfer = transfer;
    traits.m_ReloadSafe = reload_safe;
    traits.m_Plain = plain;
    traits.m_ZeroValid = zero_valid;
}

template <typename Instance>
void apply_formula_eval(const Instance& instance, TypeTraits& traits, bool no_padding,
                        bool strict_promises) {
    const auto& decl = *instance.m_InstanceOf;
    const auto vals = decl.m_CapFormulas.EvalAll(instance.m_InstanceArgs);
    traits.m_Destructor = decl.m_Destructor != nullptr;
    if constexpr (!requires { instance.m_Fields; }) {
        traits.m_Enumeration = true;
    }
    traits.m_Copyable = !decl.m_NotCopy && vals[static_cast<size_t>(CapProp::Copyable)];
    traits.m_Cleanup = vals[static_cast<size_t>(CapProp::Cleanup)];
    traits.m_Results = vals[static_cast<size_t>(CapProp::Results)];
    traits.m_LinearRoot = vals[static_cast<size_t>(CapProp::LinearRoot)];
    traits.m_Linear = vals[static_cast<size_t>(CapProp::Linear)];
    traits.m_ReleasedLinear = vals[static_cast<size_t>(CapProp::ReleasedLinear)];
    traits.m_Interior = vals[static_cast<size_t>(CapProp::Interior)];
    traits.m_MutableBorrows = vals[static_cast<size_t>(CapProp::MutableBorrows)];
    traits.m_LoanDrop = vals[static_cast<size_t>(CapProp::LoanDrop)];
    traits.m_Share = !decl.m_NotShare && vals[static_cast<size_t>(CapProp::Share)];
    traits.m_Transfer = !decl.m_NotTransfer && vals[static_cast<size_t>(CapProp::Transfer)];
    traits.m_ReloadSafe = !decl.m_NotReloadSafe && vals[static_cast<size_t>(CapProp::ReloadSafe)];
    bool plain = !decl.m_NotCopy && !traits.m_Parametric && no_padding &&
                 vals[static_cast<size_t>(CapProp::Plain)];
    if (plain) {
        each_field(instance, [&](const Type& t) { plain = plain && t.Caps().m_Plain; });
    }
    if (strict_promises) {
        if (!copy_promise_holds(decl, instance.m_InstanceArgs)) {
            traits.m_Copyable = false;
        }
        if (!plain_promise_holds(decl, instance.m_InstanceArgs)) {
            plain = false;
        }
    }
    traits.m_Plain = plain;
    traits.m_ZeroValid = !traits.m_Parametric && vals[static_cast<size_t>(CapProp::ZeroValid)];
    if constexpr (requires { instance.m_Fields; }) {
        apply_instance_overrides(traits, decl);
    }
}

template <typename Instance>
void settle_instance_traits_impl_t(const Instance& instance, TypeTraits& traits, bool no_padding,
                                   bool strict_promises) {
    const auto& declaration = *instance.m_InstanceOf;
    if (declaration.m_CapFormulas.m_Valid) {
        apply_formula_eval(instance, traits, no_padding, strict_promises);
        return;
    }
    traits.m_Destructor = declaration.m_Destructor != nullptr;
    traits.m_LinearRoot = derive_linear_root_t(instance, declaration.m_Linear);
    bool view;
    if constexpr (requires { instance.m_Fields; }) {
        view = declaration.m_RefStruct;
        settle_traits_direct_t(traits, instance, false, no_padding, strict_promises);
        apply_instance_overrides(traits, declaration);
    } else {
        view = declaration.m_RefEnum;
        traits.m_Enumeration = true;
        settle_traits_direct_t(traits, instance, false, false, strict_promises);
    }
    if (traits.m_Destructor && !view && !traits.m_NeverDrops) {
        traits.m_ReleasedLinear =
            traits.m_ReleasedLinear ||
            std::ranges::any_of(instance.m_InstanceArgs, &Type::ContainsReleasedLinear);
    }
}

template <typename Item> void seed_item_t(Item& item, bool interior, bool no_padding) {
    auto& traits = *item.m_Type.m_Traits;
    if (item.m_InstanceOf) {
        traits.m_Destructor = item.m_InstanceOf->m_Destructor != nullptr;
    }
    if constexpr (requires { item.m_Tuple; }) {
        if (item.m_Tuple) {
            traits.m_Borrows = false;
            item.m_RefStruct = false;
        }
    } else {
        traits.m_Enumeration = true;
    }
    traits.m_InteriorRoot = traits.m_InteriorRoot || interior;
    traits.m_Copyable = true;
    traits.m_Cleanup = false;
    traits.m_LinearRoot = false;
    traits.m_Linear = false;
    traits.m_ReleasedLinear = false;
    traits.m_LoanDrop = false;
    traits.m_Results = false;
    traits.m_Interior = false;
    traits.m_MutableBorrows = false;
    traits.m_Share = true;
    traits.m_Transfer = true;
    traits.m_ReloadSafe = true;
    if constexpr (requires { item.m_Fields; }) {
        const auto* root = root_decl(item);
        traits.m_Plain = !traits.m_Parametric && !traits.m_NeverDrops && !traits.m_Destructor &&
                       !root->m_CUnion && !root->m_COpaque && !root->m_Closure && !root->m_AsyncFn &&
                       no_padding;
        traits.m_ZeroValid =
            root->m_CEnum || (!traits.m_Parametric && !traits.m_NeverDrops && !traits.m_Destructor &&
                             !root->m_COpaque && !root->m_Closure && !root->m_AsyncFn);
    } else {
        traits.m_Plain = false;
        traits.m_ZeroValid = false;
    }
}

template <typename Item>
bool evaluate_prop_t(Item& item, CapProp prop, bool interior, bool no_padding,
                     bool strict_promises) {
    auto& traits = *item.m_Type.m_Traits;
    const auto* root = root_decl(item);
    bool next = false;
    switch (prop) {
    case CapProp::LinearRoot:
        if (item.m_InstanceOf) {
            next = derive_linear_root_t(item, item.m_InstanceOf->m_Linear);
        } else {
            next = item.m_Linear;
        }
        break;
    case CapProp::Borrows:
        if constexpr (requires { item.m_Tuple; }) {
            if (item.m_Tuple) {
                next = std::ranges::any_of(item.m_Fields,
                                           [](const Field& f) { return f.m_Type.ContainsBorrow(); });
                item.m_RefStruct = next;
            } else {
                next = traits.m_Borrows;
            }
        } else {
            next = traits.m_Borrows;
        }
        break;
    case CapProp::Copyable:
        if constexpr (requires { item.m_Fields; }) {
            if (root->m_ClosureOnce || root->m_AsyncFn) {
                next = false;
                break;
            }
        }
        if (root->m_NotCopy || traits.m_Destructor || traits.m_LinearRoot ||
            (strict_promises && root->m_PublicSymbol && !is_tuple_decl(*root) &&
             !root->m_PromisedCopy && !root->m_PromisedPlain)) {
            next = false;
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.Copyable(); });
            if (strict_promises && !copy_promise_holds(*root, item.m_InstanceArgs)) {
                next = false;
            }
        }
        break;
    case CapProp::Cleanup:
        if constexpr (requires { item.m_Fields; }) {
            if (root->m_AsyncFn) {
                next = true;
                break;
            }
        }
        if (traits.m_Destructor) {
            next = true;
        } else if (traits.m_NeverDrops) {
            next = false;
        } else {
            next = false;
            each_field(item, [&](const Type& t) { next = next || t.NeedsCleanup(); });
        }
        break;
    case CapProp::Results:
        each_field(item, [&](const Type& t) { next = next || t.ContainsResult(); });
        break;
    case CapProp::Linear:
        if constexpr (requires { item.m_Fields; }) {
            if (root->m_AsyncFn) {
                next = false;
                break;
            }
        }
        if (traits.m_LinearRoot) {
            next = true;
        } else if (traits.m_NeverDrops) {
            next = false;
        } else {
            each_field(item, [&](const Type& t) {
                next = next || (t.ContainsLinear() && !drop_fn_releases(traits, t));
            });
        }
        break;
    case CapProp::ReleasedLinear:
        if constexpr (requires { item.m_Fields; }) {
            if (root->m_AsyncFn) {
                next = true;
                break;
            }
        }
        if (traits.m_NeverDrops) {
            next = false;
        } else {
            each_field(item, [&](const Type& t) {
                next = next || (t.ContainsLinear() && drop_fn_releases(traits, t)) ||
                       t.ContainsReleasedLinear();
            });
            if (traits.m_Destructor && !is_view_type(item) && item.m_InstanceOf) {
                next = next ||
                       std::ranges::any_of(item.m_InstanceArgs, &Type::ContainsReleasedLinear);
            }
        }
        break;
    case CapProp::Interior:
        next = traits.m_InteriorRoot || interior;
        each_field(item, [&](const Type& t) { next = next || t.ContainsInteriorMut(); });
        break;
    case CapProp::MutableBorrows:
        each_field(item, [&](const Type& t) { next = next || t.ContainsMutableBorrow(); });
        break;
    case CapProp::LoanDrop:
        if (!traits.m_NeverDrops) {
            each_field(item, [&](const Type& t) { next = next || t.DropReadsLoans(); });
        }
        break;
    case CapProp::Share:
        if (root->m_NotShare || traits.m_InteriorRoot || interior) {
            next = false;
        } else if constexpr (requires { item.m_AsyncFn; }) {
            if (root->m_AsyncFn) {
                next = async_marker_satisfied(item, CapProp::Share);
            } else if (root->m_UnsafeShare) {
                next = override_satisfied(root->m_ShareNeeds, item.m_InstanceArgs);
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.Caps().m_Share; });
            }
        } else if (root->m_UnsafeShare) {
            next = override_satisfied(root->m_ShareNeeds, item.m_InstanceArgs);
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.Caps().m_Share; });
        }
        break;
    case CapProp::Transfer:
        if (root->m_NotTransfer) {
            next = false;
        } else if constexpr (requires { item.m_AsyncFn; }) {
            if (root->m_AsyncFn) {
                next = async_marker_satisfied(item, CapProp::Transfer);
            } else if (root->m_UnsafeTransfer) {
                next = override_satisfied(root->m_TransferNeeds, item.m_InstanceArgs);
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.Caps().m_Transfer; });
            }
        } else if (root->m_UnsafeTransfer) {
            next = override_satisfied(root->m_TransferNeeds, item.m_InstanceArgs);
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.Caps().m_Transfer; });
        }
        break;
    case CapProp::ReloadSafe: {
        bool is_closure = false;
        if constexpr (requires { item.m_Fields; }) {
            is_closure = root->m_Closure != nullptr;
        }
        if (root->m_NotReloadSafe || traits.m_Borrows || is_closure) {
            next = false;
        } else if (root->m_UnsafeReloadSafe) {
            next = override_satisfied(root->m_ReloadSafeNeeds, item.m_InstanceArgs);
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.Caps().m_ReloadSafe; });
        }
        break;
    }
    case CapProp::Plain:
        if constexpr (requires { item.m_Fields; }) {
            if (root->m_NotCopy || !no_padding || traits.m_Parametric || traits.m_NeverDrops ||
                traits.m_Destructor || root->m_CUnion || root->m_COpaque || root->m_Closure ||
                root->m_AsyncFn ||
                (strict_promises && root->m_PublicSymbol && !is_tuple_decl(*root) &&
                 !root->m_PromisedPlain)) {
                next = false;
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.Caps().m_Plain; });
                if (strict_promises && !plain_promise_holds(*root, item.m_InstanceArgs)) {
                    next = false;
                }
            }
        } else {
            next = false;
        }
        break;
    case CapProp::ZeroValid:
        if constexpr (requires { item.m_Fields; }) {
            if (root->m_CEnum) {
                next = true;
            } else if (traits.m_Parametric || traits.m_NeverDrops || traits.m_Destructor ||
                       root->m_COpaque || root->m_Closure || root->m_AsyncFn) {
                next = false;
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.Caps().m_ZeroValid; });
            }
        } else {
            next = false;
        }
        break;
    case CapProp::NullableZeroValid:
    case CapProp::Count:
        return false;
    }

    const bool old = get_trait_prop(traits, prop);
    if (old != next) {
        set_trait_prop(traits, prop, next);
        return true;
    }
    return false;
}

template <typename Item> bool marker_override_is_redundant_impl_t(const Item& item, CapProp prop) {
    const std::vector<uint8_t>* needs = nullptr;
    if (prop == CapProp::Share) {
        if (!item.m_UnsafeShare || item.m_NotShare) {
            return false;
        }
        needs = &item.m_ShareNeeds;
    } else if (prop == CapProp::Transfer) {
        if (!item.m_UnsafeTransfer || item.m_NotTransfer) {
            return false;
        }
        needs = &item.m_TransferNeeds;
    } else if (prop == CapProp::ReloadSafe) {
        if (!item.m_UnsafeReloadSafe || item.m_NotReloadSafe) {
            return false;
        }
        needs = &item.m_ReloadSafeNeeds;
    } else {
        return false;
    }
    if (item.m_Type.m_Traits && item.m_Type.m_Traits->m_InteriorRoot && prop == CapProp::Share) {
        return false;
    }
    if constexpr (requires { item.m_AsyncFn; }) {
        if (item.m_AsyncFn) {
            return false;
        }
        if (prop == CapProp::ReloadSafe &&
            ((item.m_Type.m_Traits && item.m_Type.m_Traits->m_Borrows) || item.m_RefStruct || item.m_Closure)) {
            return false;
        }
    } else {
        if (prop == CapProp::ReloadSafe &&
            ((item.m_Type.m_Traits && item.m_Type.m_Traits->m_Borrows) || item.m_RefEnum)) {
            return false;
        }
    }
    bool ok = true;
    each_field(item, [&](const Type& f) {
        if (ok &&
            !type_holds_structural_marker(f, prop, item.m_Generics, *needs, item.m_Type.m_Name.Str())) {
            ok = false;
        }
    });
    return ok;
}

} // namespace

bool derive_linear_root(const Structure& instance, bool declared_linear) {
    return derive_linear_root_t(instance, declared_linear);
}

bool derive_linear_root(const Enumeration& instance, bool declared_linear) {
    return derive_linear_root_t(instance, declared_linear);
}

void settle_traits_direct(TypeTraits& traits, const Structure& item, bool interior, bool no_padding,
                          bool strict_promises) {
    settle_traits_direct_t(traits, item, interior, no_padding, strict_promises);
}

void settle_traits_direct(TypeTraits& traits, const Enumeration& item, bool interior,
                          bool no_padding, bool strict_promises) {
    settle_traits_direct_t(traits, item, interior, no_padding, strict_promises);
}

void settle_instance_traits_impl(const Structure& instance, TypeTraits& traits, bool no_padding,
                                 bool strict_promises) {
    settle_instance_traits_impl_t(instance, traits, no_padding, strict_promises);
}

void settle_instance_traits_impl(const Enumeration& instance, TypeTraits& traits, bool no_padding,
                                 bool strict_promises) {
    settle_instance_traits_impl_t(instance, traits, no_padding, strict_promises);
}

void seed_item(Structure& item, bool interior, bool no_padding) {
    seed_item_t(item, interior, no_padding);
}

void seed_item(Enumeration& item, bool interior, bool no_padding) {
    seed_item_t(item, interior, no_padding);
}

bool evaluate_prop(Structure& item, CapProp prop, bool interior, bool no_padding,
                   bool strict_promises) {
    return evaluate_prop_t(item, prop, interior, no_padding, strict_promises);
}

bool evaluate_prop(Enumeration& item, CapProp prop, bool interior, bool no_padding,
                   bool strict_promises) {
    return evaluate_prop_t(item, prop, interior, no_padding, strict_promises);
}

bool marker_override_is_redundant_impl(const Structure& item, CapProp prop) {
    return marker_override_is_redundant_impl_t(item, prop);
}

bool marker_override_is_redundant_impl(const Enumeration& item, CapProp prop) {
    return marker_override_is_redundant_impl_t(item, prop);
}

} // namespace Agni::capability_detail
