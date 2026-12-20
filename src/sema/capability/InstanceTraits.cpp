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
    return traits.destructor && !traits.enumeration && field.form == Type::Optional;
}

bool override_satisfied(const std::vector<uint8_t>& needs, const std::vector<Type>& args) {
    static constexpr std::pair<CapProp, uint8_t> table[] = {
        {CapProp::Share, marker_need_share},
        {CapProp::Transfer, marker_need_transfer},
        {CapProp::ReloadSafe, marker_need_reload_safe},
        {CapProp::Copyable, marker_need_copy},
        {CapProp::Plain, marker_need_plain},
    };
    for (size_t i = 0; i < needs.size() && i < args.size(); ++i) {
        if (needs[i] == 0) {
            continue;
        }
        const Caps arg_caps = args[i].caps();
        for (const auto& [req_prop, bit] : table) {
            if ((needs[i] & bit) && !arg_caps.Get(req_prop)) {
                return false;
            }
        }
    }
    return true;
}

void apply_instance_overrides(TypeTraits& traits, const Structure& template_struct) {
    if (template_struct.closure_once) {
        traits.copyable = false;
    }
    if (template_struct.closure) {
        traits.reload_safe = false;
        traits.plain = false;
        traits.zero_valid = false;
    }
    if (template_struct.async_fn) {
        traits.copyable = false;
        traits.cleanup = true;
        traits.released_linear = true;
        traits.linear_root = false;
        traits.linear = false;
        traits.plain = false;
        traits.zero_valid = false;
    }
}

bool get_trait_prop(const TypeTraits& t, CapProp prop) noexcept {
    switch (prop) {
    case CapProp::Copyable:
        return t.copyable;
    case CapProp::Cleanup:
        return t.cleanup;
    case CapProp::Results:
        return t.results;
    case CapProp::Linear:
        return t.linear;
    case CapProp::ReleasedLinear:
        return t.released_linear;
    case CapProp::Interior:
        return t.interior;
    case CapProp::Borrows:
        return t.borrows;
    case CapProp::MutableBorrows:
        return t.mutable_borrows;
    case CapProp::LoanDrop:
        return t.loan_drop;
    case CapProp::Share:
        return t.share;
    case CapProp::Transfer:
        return t.transfer;
    case CapProp::ReloadSafe:
        return t.reload_safe;
    case CapProp::Plain:
        return t.plain;
    case CapProp::ZeroValid:
        return t.zero_valid;
    case CapProp::LinearRoot:
        return t.linear_root;
    case CapProp::NullableZeroValid:
    case CapProp::Count:
        return false;
    }
    return false;
}

void set_trait_prop(TypeTraits& t, CapProp prop, bool value) noexcept {
    switch (prop) {
    case CapProp::Copyable:
        t.copyable = value;
        return;
    case CapProp::Cleanup:
        t.cleanup = value;
        return;
    case CapProp::Results:
        t.results = value;
        return;
    case CapProp::Linear:
        t.linear = value;
        return;
    case CapProp::ReleasedLinear:
        t.released_linear = value;
        return;
    case CapProp::Interior:
        t.interior = value;
        return;
    case CapProp::Borrows:
        t.borrows = value;
        return;
    case CapProp::MutableBorrows:
        t.mutable_borrows = value;
        return;
    case CapProp::LoanDrop:
        t.loan_drop = value;
        return;
    case CapProp::Share:
        t.share = value;
        return;
    case CapProp::Transfer:
        t.transfer = value;
        return;
    case CapProp::ReloadSafe:
        t.reload_safe = value;
        return;
    case CapProp::Plain:
        t.plain = value;
        return;
    case CapProp::ZeroValid:
        t.zero_valid = value;
        return;
    case CapProp::LinearRoot:
        t.linear_root = value;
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
    const auto bit = prop == CapProp::Share      ? marker_need_share
                     : prop == CapProp::Transfer ? marker_need_transfer
                                                 : marker_need_reload_safe;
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
        switch (cap_leaf_rule(t->form)) {
        case CapLeafRule::Parameter: {
            bool ok = false;
            const auto b = cur_prop == CapProp::Share      ? marker_need_share
                           : cur_prop == CapProp::Transfer ? marker_need_transfer
                                                           : marker_need_reload_safe;
            for (size_t i = 0; i < generics.size() && i < needs.size(); ++i) {
                if (generics[i].name == t->name.str()) {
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
            if (cur_prop == CapProp::ReloadSafe || !t->element ||
                t->element->form == Type::Interface) {
                return false;
            }
            stack.push_back({t->element.get(), CapProp::Share});
            break;
        case CapLeafRule::MutRef:
            if (cur_prop == CapProp::ReloadSafe || !t->element) {
                return false;
            }
            if (t->element->form == Type::Interface) {
                if (cur_prop == CapProp::Transfer && t->element->fn_interface_transfer()) {
                    return true;
                }
                return false;
            }
            stack.push_back({t->element.get(), cur_prop});
            break;
        case CapLeafRule::Owner:
            if (!t->element || (t->element->form == Type::Interface &&
                                (cur_prop == CapProp::Share || cur_prop == CapProp::Transfer ||
                                 cur_prop == CapProp::ReloadSafe))) {
                return t->element && cur_prop == CapProp::Transfer &&
                       t->element->fn_interface_transfer();
            }
            stack.push_back({t->element.get(), cur_prop});
            break;
        case CapLeafRule::Optional:
        case CapLeafRule::Array:
            stack.push_back({t->element.get(), cur_prop});
            break;
        case CapLeafRule::Result:
            stack.push_back({t->element.get(), cur_prop});
            stack.push_back({t->error.get(), cur_prop});
            break;
        case CapLeafRule::Tuple:
            if (!t->params) {
                return false;
            }
            for (const auto& p : *t->params) {
                stack.push_back({&p, cur_prop});
            }
            break;
        case CapLeafRule::Nominal:
            if (t->name == self_name) {
                break;
            }
            if (t->traits && t->traits->parametric) {
                const std::string& nm = t->name.str();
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
                        expected += generics[i].name;
                    }
                    return cleaned == expected;
                };
                if (is_identity_self_inst()) {
                    break;
                }
                return false;
            }
            if (!t->caps().Get(cur_prop)) {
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
    if constexpr (requires { instance.instance_of->ref_struct; }) {
        if (instance.instance_of->closure || instance.instance_of->async_fn) {
            return declared_linear;
        }
        if (instance.instance_of->ref_struct || instance.type.traits->never_drops ||
            is_meta_descriptor(*instance.instance_of)) {
            return declared_linear;
        }
    } else {
        if (instance.instance_of->ref_enum) {
            return declared_linear;
        }
    }
    const auto& declared = instance.instance_of->generics;
    for (size_t i = 0; i < declared.size() && i < instance.instance_args.size(); ++i) {
        if (declared[i].linear && instance.instance_args[i].contains_linear()) {
            return true;
        }
    }
    return declared_linear;
}

template <typename Decl> bool copy_promise_holds(const Decl& decl, const std::vector<Type>& args) {
    if (is_tuple_decl(decl) || !decl.public_symbol) {
        return true;
    }
    if (decl.promised_copy) {
        return decl.copy_needs.empty() || override_satisfied(decl.copy_needs, args);
    }
    if (decl.promised_plain) {
        return decl.plain_needs.empty() || override_satisfied(decl.plain_needs, args);
    }
    return false;
}

template <typename Decl> bool plain_promise_holds(const Decl& decl, const std::vector<Type>& args) {
    if (is_tuple_decl(decl) || !decl.public_symbol) {
        return true;
    }
    return decl.promised_plain &&
           (decl.plain_needs.empty() || override_satisfied(decl.plain_needs, args));
}

template <typename Item> bool async_marker_satisfied(const Item& item, CapProp prop) {
    if constexpr (requires { item.async_fn; }) {
        const auto* root = root_decl(item);
        const auto* fn = root->async_fn;
        if (!fn) {
            return true;
        }
        const auto policy = TaskPolicy(*fn);
        if (policy == "local" || (prop == CapProp::Share && policy == "no_share")) {
            return false;
        }
        for (size_t i = 0; i < fn->parameters.size(); ++i) {
            const Type* param_type = &fn->parameters[i].type;
            if (item.instance_of) {
                if (!item.async_slots.empty() && i >= item.async_slots.size()) {
                    return false;
                }
                const size_t idx = item.async_slots.empty() ? i : item.async_slots[i].value;
                if (idx >= item.fields.size()) {
                    return false;
                }
                param_type = &item.fields[idx].type;
            }
            if (!param_type->caps().Get(prop)) {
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
    if constexpr (requires { item.fields; }) {
        is_closure = root->closure != nullptr;
        is_async = root->async_fn != nullptr;
        is_c_union = root->c_union;
        is_c_opaque = root->c_opaque;
        is_c_enum = root->c_enum;
    } else {
        is_enum = true;
        traits.enumeration = true;
    }
    traits.interior_root = traits.interior_root || interior;

    auto storage = Caps::Aggregate(traits.destructor, traits.linear_root);
    traits.results = false;
    traits.linear = traits.linear_root;
    traits.released_linear = false;
    traits.interior = traits.interior_root;
    traits.mutable_borrows = false;
    traits.loan_drop = false;
    bool share = !traits.interior_root;
    bool transfer = true;
    bool reload_safe = !traits.borrows && !is_closure;
    bool plain = !is_enum && !traits.parametric && !traits.never_drops && !traits.destructor &&
                 !is_c_union && !is_c_opaque && !is_closure && !is_async && no_padding;
    bool zero_valid =
        !is_enum && (is_c_enum || (!traits.parametric && !traits.never_drops &&
                                   !traits.destructor && !is_c_opaque && !is_closure && !is_async));

    each_field(item, [&](const Type& t) {
        const Caps fc = t.caps();
        traits.mutable_borrows = traits.mutable_borrows || fc.m_MutableBorrows;
        traits.loan_drop = traits.loan_drop || (!traits.never_drops && fc.m_LoanDrop);
        if (traits.never_drops) {
            storage.m_Copyable = storage.m_Copyable && fc.m_Copyable;
        } else {
            storage.m_Copyable = storage.m_Copyable && fc.m_Copyable;
            storage.m_Cleanup = storage.m_Cleanup || fc.m_Cleanup;
        }
        traits.results = traits.results || fc.m_Results;
        traits.linear =
            traits.linear || (!traits.never_drops && fc.m_Linear && !drop_fn_releases(traits, t));
        traits.released_linear =
            traits.released_linear ||
            (!traits.never_drops &&
             ((fc.m_Linear && drop_fn_releases(traits, t)) || fc.m_ReleasedLinear));
        traits.interior = traits.interior || fc.m_Interior;
        share = share && fc.m_Share;
        transfer = transfer && fc.m_Transfer;
        reload_safe = reload_safe && fc.m_ReloadSafe;
        plain = plain && fc.m_Plain;
        zero_valid = zero_valid && (is_c_enum || fc.m_ZeroValid);
    });

    if (root->not_share || traits.interior_root) {
        share = false;
    } else if constexpr (requires { item.async_fn; }) {
        if (root->async_fn) {
            share = async_marker_satisfied(item, CapProp::Share);
        } else if (root->unsafe_share) {
            share = override_satisfied(root->share_needs, item.instance_args);
        }
    } else if (root->unsafe_share) {
        share = override_satisfied(root->share_needs, item.instance_args);
    }

    if (root->not_transfer) {
        transfer = false;
    } else if constexpr (requires { item.async_fn; }) {
        if (root->async_fn) {
            transfer = async_marker_satisfied(item, CapProp::Transfer);
        } else if (root->unsafe_transfer) {
            transfer = override_satisfied(root->transfer_needs, item.instance_args);
        }
    } else if (root->unsafe_transfer) {
        transfer = override_satisfied(root->transfer_needs, item.instance_args);
    }

    if (root->not_reload_safe || traits.borrows || is_closure) {
        reload_safe = false;
    } else if (root->unsafe_reload_safe) {
        reload_safe = override_satisfied(root->reload_safe_needs, item.instance_args);
    }

    if (root->not_copy) {
        storage.m_Copyable = false;
        plain = false;
    } else if (strict_promises) {
        if (!copy_promise_holds(*root, item.instance_args)) {
            storage.m_Copyable = false;
        }
        if (!plain_promise_holds(*root, item.instance_args)) {
            plain = false;
        }
    }

    traits.copyable = storage.m_Copyable;
    traits.cleanup = storage.m_Cleanup;
    traits.share = share;
    traits.transfer = transfer;
    traits.reload_safe = reload_safe;
    traits.plain = plain;
    traits.zero_valid = zero_valid;
}

template <typename Instance>
void apply_formula_eval(const Instance& instance, TypeTraits& traits, bool no_padding,
                        bool strict_promises) {
    const auto& decl = *instance.instance_of;
    const auto vals = decl.cap_formulas.EvalAll(instance.instance_args);
    traits.destructor = decl.destructor != nullptr;
    if constexpr (!requires { instance.fields; }) {
        traits.enumeration = true;
    }
    traits.copyable = !decl.not_copy && vals[static_cast<size_t>(CapProp::Copyable)];
    traits.cleanup = vals[static_cast<size_t>(CapProp::Cleanup)];
    traits.results = vals[static_cast<size_t>(CapProp::Results)];
    traits.linear_root = vals[static_cast<size_t>(CapProp::LinearRoot)];
    traits.linear = vals[static_cast<size_t>(CapProp::Linear)];
    traits.released_linear = vals[static_cast<size_t>(CapProp::ReleasedLinear)];
    traits.interior = vals[static_cast<size_t>(CapProp::Interior)];
    traits.mutable_borrows = vals[static_cast<size_t>(CapProp::MutableBorrows)];
    traits.loan_drop = vals[static_cast<size_t>(CapProp::LoanDrop)];
    traits.share = !decl.not_share && vals[static_cast<size_t>(CapProp::Share)];
    traits.transfer = !decl.not_transfer && vals[static_cast<size_t>(CapProp::Transfer)];
    traits.reload_safe = !decl.not_reload_safe && vals[static_cast<size_t>(CapProp::ReloadSafe)];
    bool plain = !decl.not_copy && !traits.parametric && no_padding &&
                 vals[static_cast<size_t>(CapProp::Plain)];
    if (plain) {
        each_field(instance, [&](const Type& t) { plain = plain && t.caps().m_Plain; });
    }
    if (strict_promises) {
        if (!copy_promise_holds(decl, instance.instance_args)) {
            traits.copyable = false;
        }
        if (!plain_promise_holds(decl, instance.instance_args)) {
            plain = false;
        }
    }
    traits.plain = plain;
    traits.zero_valid = !traits.parametric && vals[static_cast<size_t>(CapProp::ZeroValid)];
    if constexpr (requires { instance.fields; }) {
        apply_instance_overrides(traits, decl);
    }
}

template <typename Instance>
void settle_instance_traits_impl_t(const Instance& instance, TypeTraits& traits, bool no_padding,
                                   bool strict_promises) {
    const auto& declaration = *instance.instance_of;
    if (declaration.cap_formulas.m_Valid) {
        apply_formula_eval(instance, traits, no_padding, strict_promises);
        return;
    }
    traits.destructor = declaration.destructor != nullptr;
    traits.linear_root = derive_linear_root_t(instance, declaration.linear);
    bool view;
    if constexpr (requires { instance.fields; }) {
        view = declaration.ref_struct;
        settle_traits_direct_t(traits, instance, false, no_padding, strict_promises);
        apply_instance_overrides(traits, declaration);
    } else {
        view = declaration.ref_enum;
        traits.enumeration = true;
        settle_traits_direct_t(traits, instance, false, false, strict_promises);
    }
    if (traits.destructor && !view && !traits.never_drops) {
        traits.released_linear =
            traits.released_linear ||
            std::ranges::any_of(instance.instance_args, &Type::contains_released_linear);
    }
}

template <typename Item> void seed_item_t(Item& item, bool interior, bool no_padding) {
    auto& traits = *item.type.traits;
    if (item.instance_of) {
        traits.destructor = item.instance_of->destructor != nullptr;
    }
    if constexpr (requires { item.tuple; }) {
        if (item.tuple) {
            traits.borrows = false;
            item.ref_struct = false;
        }
    } else {
        traits.enumeration = true;
    }
    traits.interior_root = traits.interior_root || interior;
    traits.copyable = true;
    traits.cleanup = false;
    traits.linear_root = false;
    traits.linear = false;
    traits.released_linear = false;
    traits.loan_drop = false;
    traits.results = false;
    traits.interior = false;
    traits.mutable_borrows = false;
    traits.share = true;
    traits.transfer = true;
    traits.reload_safe = true;
    if constexpr (requires { item.fields; }) {
        const auto* root = root_decl(item);
        traits.plain = !traits.parametric && !traits.never_drops && !traits.destructor &&
                       !root->c_union && !root->c_opaque && !root->closure && !root->async_fn &&
                       no_padding;
        traits.zero_valid =
            root->c_enum || (!traits.parametric && !traits.never_drops && !traits.destructor &&
                             !root->c_opaque && !root->closure && !root->async_fn);
    } else {
        traits.plain = false;
        traits.zero_valid = false;
    }
}

template <typename Item>
bool evaluate_prop_t(Item& item, CapProp prop, bool interior, bool no_padding,
                     bool strict_promises) {
    auto& traits = *item.type.traits;
    const auto* root = root_decl(item);
    bool next = false;
    switch (prop) {
    case CapProp::LinearRoot:
        if (item.instance_of) {
            next = derive_linear_root_t(item, item.instance_of->linear);
        } else {
            next = item.linear;
        }
        break;
    case CapProp::Borrows:
        if constexpr (requires { item.tuple; }) {
            if (item.tuple) {
                next = std::ranges::any_of(item.fields,
                                           [](const Field& f) { return f.type.contains_borrow(); });
                item.ref_struct = next;
            } else {
                next = traits.borrows;
            }
        } else {
            next = traits.borrows;
        }
        break;
    case CapProp::Copyable:
        if constexpr (requires { item.fields; }) {
            if (root->closure_once || root->async_fn) {
                next = false;
                break;
            }
        }
        if (root->not_copy || traits.destructor || traits.linear_root ||
            (strict_promises && root->public_symbol && !is_tuple_decl(*root) &&
             !root->promised_copy && !root->promised_plain)) {
            next = false;
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.copyable(); });
            if (strict_promises && !copy_promise_holds(*root, item.instance_args)) {
                next = false;
            }
        }
        break;
    case CapProp::Cleanup:
        if constexpr (requires { item.fields; }) {
            if (root->async_fn) {
                next = true;
                break;
            }
        }
        if (traits.destructor) {
            next = true;
        } else if (traits.never_drops) {
            next = false;
        } else {
            next = false;
            each_field(item, [&](const Type& t) { next = next || t.needs_cleanup(); });
        }
        break;
    case CapProp::Results:
        each_field(item, [&](const Type& t) { next = next || t.contains_result(); });
        break;
    case CapProp::Linear:
        if constexpr (requires { item.fields; }) {
            if (root->async_fn) {
                next = false;
                break;
            }
        }
        if (traits.linear_root) {
            next = true;
        } else if (traits.never_drops) {
            next = false;
        } else {
            each_field(item, [&](const Type& t) {
                next = next || (t.contains_linear() && !drop_fn_releases(traits, t));
            });
        }
        break;
    case CapProp::ReleasedLinear:
        if constexpr (requires { item.fields; }) {
            if (root->async_fn) {
                next = true;
                break;
            }
        }
        if (traits.never_drops) {
            next = false;
        } else {
            each_field(item, [&](const Type& t) {
                next = next || (t.contains_linear() && drop_fn_releases(traits, t)) ||
                       t.contains_released_linear();
            });
            if (traits.destructor && !is_view_type(item) && item.instance_of) {
                next = next ||
                       std::ranges::any_of(item.instance_args, &Type::contains_released_linear);
            }
        }
        break;
    case CapProp::Interior:
        next = traits.interior_root || interior;
        each_field(item, [&](const Type& t) { next = next || t.contains_interior_mut(); });
        break;
    case CapProp::MutableBorrows:
        each_field(item, [&](const Type& t) { next = next || t.contains_mutable_borrow(); });
        break;
    case CapProp::LoanDrop:
        if (!traits.never_drops) {
            each_field(item, [&](const Type& t) { next = next || t.drop_reads_loans(); });
        }
        break;
    case CapProp::Share:
        if (root->not_share || traits.interior_root || interior) {
            next = false;
        } else if constexpr (requires { item.async_fn; }) {
            if (root->async_fn) {
                next = async_marker_satisfied(item, CapProp::Share);
            } else if (root->unsafe_share) {
                next = override_satisfied(root->share_needs, item.instance_args);
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.caps().m_Share; });
            }
        } else if (root->unsafe_share) {
            next = override_satisfied(root->share_needs, item.instance_args);
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.caps().m_Share; });
        }
        break;
    case CapProp::Transfer:
        if (root->not_transfer) {
            next = false;
        } else if constexpr (requires { item.async_fn; }) {
            if (root->async_fn) {
                next = async_marker_satisfied(item, CapProp::Transfer);
            } else if (root->unsafe_transfer) {
                next = override_satisfied(root->transfer_needs, item.instance_args);
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.caps().m_Transfer; });
            }
        } else if (root->unsafe_transfer) {
            next = override_satisfied(root->transfer_needs, item.instance_args);
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.caps().m_Transfer; });
        }
        break;
    case CapProp::ReloadSafe: {
        bool is_closure = false;
        if constexpr (requires { item.fields; }) {
            is_closure = root->closure != nullptr;
        }
        if (root->not_reload_safe || traits.borrows || is_closure) {
            next = false;
        } else if (root->unsafe_reload_safe) {
            next = override_satisfied(root->reload_safe_needs, item.instance_args);
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.caps().m_ReloadSafe; });
        }
        break;
    }
    case CapProp::Plain:
        if constexpr (requires { item.fields; }) {
            if (root->not_copy || !no_padding || traits.parametric || traits.never_drops ||
                traits.destructor || root->c_union || root->c_opaque || root->closure ||
                root->async_fn ||
                (strict_promises && root->public_symbol && !is_tuple_decl(*root) &&
                 !root->promised_plain)) {
                next = false;
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.caps().m_Plain; });
                if (strict_promises && !plain_promise_holds(*root, item.instance_args)) {
                    next = false;
                }
            }
        } else {
            next = false;
        }
        break;
    case CapProp::ZeroValid:
        if constexpr (requires { item.fields; }) {
            if (root->c_enum) {
                next = true;
            } else if (traits.parametric || traits.never_drops || traits.destructor ||
                       root->c_opaque || root->closure || root->async_fn) {
                next = false;
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.caps().m_ZeroValid; });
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
        if (!item.unsafe_share || item.not_share) {
            return false;
        }
        needs = &item.share_needs;
    } else if (prop == CapProp::Transfer) {
        if (!item.unsafe_transfer || item.not_transfer) {
            return false;
        }
        needs = &item.transfer_needs;
    } else if (prop == CapProp::ReloadSafe) {
        if (!item.unsafe_reload_safe || item.not_reload_safe) {
            return false;
        }
        needs = &item.reload_safe_needs;
    } else {
        return false;
    }
    if (item.type.traits && item.type.traits->interior_root && prop == CapProp::Share) {
        return false;
    }
    if constexpr (requires { item.async_fn; }) {
        if (item.async_fn) {
            return false;
        }
        if (prop == CapProp::ReloadSafe &&
            ((item.type.traits && item.type.traits->borrows) || item.ref_struct || item.closure)) {
            return false;
        }
    } else {
        if (prop == CapProp::ReloadSafe &&
            ((item.type.traits && item.type.traits->borrows) || item.ref_enum)) {
            return false;
        }
    }
    bool ok = true;
    each_field(item, [&](const Type& f) {
        if (ok &&
            !type_holds_structural_marker(f, prop, item.generics, *needs, item.type.name.str())) {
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
