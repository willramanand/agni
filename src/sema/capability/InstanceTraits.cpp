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

namespace Agni::CapabilityDetail
{

// RF2.d.6 F-044 (D1092): a struct with a `drop fn` does not inherit linearity from an optional
// field (`cmd: Cmd?`).
auto DropFnReleases(const TypeTraits& traits, const Type& field) -> bool
{
    return traits.m_Destructor && !traits.m_Enumeration && field.m_Form == Type::Form::Optional;
}

auto OverrideSatisfied(const std::vector<uint8_t>& needs, const std::vector<Type>& args) -> bool
{
    static constexpr std::pair<CapProp, uint8_t> k_Table[] = {
        {CapProp::Share, k_MarkerNeedShare},           {CapProp::Transfer, k_MarkerNeedTransfer},
        {CapProp::ReloadSafe, k_MarkerNeedReloadSafe}, {CapProp::Copyable, k_MarkerNeedCopy},
        {CapProp::Plain, k_MarkerNeedPlain},
    };
    for (size_t i = 0; i < needs.size() && i < args.size(); ++i)
    {
        if (needs[i] == 0)
        {
            continue;
        }
        const Caps k_ArgCaps = args[i].Caps();
        for (const auto& [k_ReqProp, k_Bit] : k_Table)
        {
            if ((needs[i] & k_Bit) && !k_ArgCaps.Get(k_ReqProp))
            {
                return false;
            }
        }
    }
    return true;
}

void ApplyInstanceOverrides(TypeTraits& traits, const Structure& templateStruct)
{
    if (templateStruct.m_ClosureOnce)
    {
        traits.m_Copyable = false;
    }
    if (templateStruct.m_Closure)
    {
        traits.m_ReloadSafe = false;
        traits.m_Plain = false;
        traits.m_ZeroValid = false;
    }
    if (templateStruct.m_AsyncFn)
    {
        traits.m_Copyable = false;
        traits.m_Cleanup = true;
        traits.m_ReleasedLinear = true;
        traits.m_LinearRoot = false;
        traits.m_Linear = false;
        traits.m_Plain = false;
        traits.m_ZeroValid = false;
        if (traits.m_Borrows && !traits.m_NeverDrops)
        {
            traits.m_LoanDrop = true;
        }
    }
}

auto GetTraitProp(const TypeTraits& t, CapProp prop) noexcept -> bool
{
    switch (prop)
    {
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

void SetTraitProp(TypeTraits& t, CapProp prop, bool value) noexcept
{
    switch (prop)
    {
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

auto TypeHoldsStructuralMarker(const Type& rootType, CapProp prop, const std::vector<GenericParam>& generics,
                               const std::vector<uint8_t>& needs, std::string_view selfName) -> bool
{
    struct Entry
    {
        const Type* m_Type;
        CapProp m_Prop;
    };
    std::vector<Entry> stack{{&rootType, prop}};
    std::unordered_set<const Type*> seenShare;
    std::unordered_set<const Type*> seenTransfer;
    std::unordered_set<const Type*> seenReload;
    const auto k_Bit = prop == CapProp::Share      ? k_MarkerNeedShare
                       : prop == CapProp::Transfer ? k_MarkerNeedTransfer
                                                   : k_MarkerNeedReloadSafe;
    while (!stack.empty())
    {
        const auto [k_T, k_CurProp] = stack.back();
        stack.pop_back();
        if (!k_T)
        {
            return false;
        }
        auto& seen = k_CurProp == CapProp::Share      ? seenShare
                     : k_CurProp == CapProp::Transfer ? seenTransfer
                                                      : seenReload;
        if (!seen.insert(k_T).second)
        {
            continue;
        }
        switch (CapLeafRule(k_T->m_Form))
        {
        case CapLeafRule::Parameter:
        {
            bool ok = false;
            const auto k_B = k_CurProp == CapProp::Share      ? k_MarkerNeedShare
                             : k_CurProp == CapProp::Transfer ? k_MarkerNeedTransfer
                                                              : k_MarkerNeedReloadSafe;
            for (size_t i = 0; i < generics.size() && i < needs.size(); ++i)
            {
                if (generics[i].m_Name == k_T->m_Name.Str())
                {
                    ok = (needs[i] & k_B) != 0;
                    break;
                }
            }
            if (!ok)
            {
                return false;
            }
            break;
        }
        case CapLeafRule::RawPointer:
        case CapLeafRule::Interface:
            return false;
        case CapLeafRule::FnPointer:
            if (k_CurProp == CapProp::ReloadSafe)
            {
                return false;
            }
            break;
        case CapLeafRule::SharedRef:
            if (k_CurProp == CapProp::ReloadSafe || !k_T->m_Element)
            {
                return false;
            }
            if (k_T->m_Element->m_Form == Type::Form::Interface)
            {
                if (!k_T->InterfaceRefMeetsMarker(k_CurProp == CapProp::Share, k_CurProp == CapProp::Transfer))
                {
                    return false;
                }
                break;
            }
            stack.push_back({k_T->m_Element.get(), CapProp::Share});
            break;
        case CapLeafRule::MutRef:
            if (k_CurProp == CapProp::ReloadSafe || !k_T->m_Element)
            {
                return false;
            }
            if (k_T->m_Element->m_Form == Type::Form::Interface)
            {
                if (!k_T->InterfaceRefMeetsMarker(k_CurProp == CapProp::Share, k_CurProp == CapProp::Transfer))
                {
                    return false;
                }
                break;
            }
            stack.push_back({k_T->m_Element.get(), k_CurProp});
            break;
        case CapLeafRule::Owner:
            if (!k_T->m_Element ||
                (k_T->m_Element->m_Form == Type::Form::Interface &&
                 (k_CurProp == CapProp::Share || k_CurProp == CapProp::Transfer || k_CurProp == CapProp::ReloadSafe)))
            {
                if (!(k_T->m_Element && k_CurProp == CapProp::Transfer && k_T->m_Element->FnInterfaceTransfer()))
                {
                    return false;
                }
                break;
            }
            stack.push_back({k_T->m_Element.get(), k_CurProp});
            break;
        case CapLeafRule::Optional:
        case CapLeafRule::Array:
            stack.push_back({k_T->m_Element.get(), k_CurProp});
            break;
        case CapLeafRule::Result:
            stack.push_back({k_T->m_Element.get(), k_CurProp});
            stack.push_back({k_T->m_Error.get(), k_CurProp});
            break;
        case CapLeafRule::Tuple:
            if (!k_T->m_Params)
            {
                return false;
            }
            for (const auto& p : *k_T->m_Params)
            {
                stack.push_back({&p, k_CurProp});
            }
            break;
        case CapLeafRule::Nominal:
            if (k_T->m_Name == selfName)
            {
                break;
            }
            if (k_T->m_Traits && k_T->m_Traits->m_Parametric)
            {
                const std::string& nm = k_T->m_Name.Str();
                const auto k_IsIdentitySelfInst = [&]()
                {
                    if (generics.empty() || nm.size() <= selfName.size() + 2 || !nm.starts_with(selfName) ||
                        nm[selfName.size()] != '<' || nm.back() != '>')
                    {
                        return false;
                    }
                    const std::string_view k_Inside =
                        std::string_view{nm}.substr(selfName.size() + 1, nm.size() - selfName.size() - 2);
                    std::string cleaned;
                    cleaned.reserve(k_Inside.size());
                    for (size_t i = 0; i < k_Inside.size();)
                    {
                        if (i + 1 < k_Inside.size() && k_Inside[i] == '@' && k_Inside[i + 1] == '{')
                        {
                            const size_t k_Close = k_Inside.find('}', i + 2);
                            if (k_Close == std::string_view::npos)
                            {
                                return false;
                            }
                            i = k_Close + 1;
                            continue;
                        }
                        cleaned.push_back(k_Inside[i++]);
                    }
                    std::string expected;
                    for (size_t i = 0; i < generics.size(); ++i)
                    {
                        if (i)
                        {
                            expected += ", ";
                        }
                        expected += generics[i].m_Name;
                    }
                    return cleaned == expected;
                };
                if (k_IsIdentitySelfInst())
                {
                    break;
                }
                return false;
            }
            if (!k_T->Caps().Get(k_CurProp))
            {
                return false;
            }
            break;
        }
    }
    (void)k_Bit;
    return true;
}

namespace
{

template <typename Instance>
auto DeriveLinearRootT(const Instance& instance, bool declaredLinear) -> bool
{
    if constexpr (requires { instance.m_InstanceOf->m_RefStruct; })
    {
        if (instance.m_InstanceOf->m_Closure || instance.m_InstanceOf->m_AsyncFn)
        {
            return declaredLinear;
        }
        if (instance.m_InstanceOf->m_RefStruct || instance.m_Type.m_Traits->m_NeverDrops ||
            IsMetaDescriptor(*instance.m_InstanceOf))
        {
            return declaredLinear;
        }
    }
    else
    {
        if (instance.m_InstanceOf->m_RefEnum)
        {
            return declaredLinear;
        }
    }
    const auto& declared = instance.m_InstanceOf->m_Generics;
    for (size_t i = 0; i < declared.size() && i < instance.m_InstanceArgs.size(); ++i)
    {
        if (declared[i].m_Linear && instance.m_InstanceArgs[i].ContainsLinear())
        {
            return true;
        }
    }
    return declaredLinear;
}

template <typename Decl>
auto CopyPromiseHolds(const Decl& decl, const std::vector<Type>& args) -> bool
{
    if (IsTupleDecl(decl) || !decl.m_PublicSymbol)
    {
        return true;
    }
    if (decl.m_PromisedCopy)
    {
        return decl.m_CopyNeeds.empty() || OverrideSatisfied(decl.m_CopyNeeds, args);
    }
    if (decl.m_PromisedPlain)
    {
        return decl.m_PlainNeeds.empty() || OverrideSatisfied(decl.m_PlainNeeds, args);
    }
    return false;
}

template <typename Decl>
auto PlainPromiseHolds(const Decl& decl, const std::vector<Type>& args) -> bool
{
    if (IsTupleDecl(decl) || !decl.m_PublicSymbol)
    {
        return true;
    }
    return decl.m_PromisedPlain && (decl.m_PlainNeeds.empty() || OverrideSatisfied(decl.m_PlainNeeds, args));
}

template <typename Item>
auto AsyncMarkerSatisfied(const Item& item, CapProp prop) -> bool
{
    if constexpr (requires { item.m_AsyncFn; })
    {
        const auto* root = RootDecl(item);
        const auto* fn = root->m_AsyncFn;
        if (!fn)
        {
            return true;
        }
        const auto k_Policy = TaskPolicy(*fn);
        if (k_Policy == "local" || (prop == CapProp::Share && k_Policy == "no_share"))
        {
            return false;
        }
        for (size_t i = 0; i < fn->m_Parameters.size(); ++i)
        {
            const Type* paramType = &fn->m_Parameters[i].m_Type;
            if (item.m_InstanceOf)
            {
                if (!item.m_AsyncSlots.empty() && i >= item.m_AsyncSlots.size())
                {
                    return false;
                }
                const size_t k_Idx = item.m_AsyncSlots.empty() ? i : item.m_AsyncSlots[i].m_Value;
                if (k_Idx >= item.m_Fields.size())
                {
                    return false;
                }
                paramType = &item.m_Fields[k_Idx].m_Type;
            }
            if (!paramType->Caps().Get(prop))
            {
                return false;
            }
        }
        return true;
    }
    else
    {
        (void)item;
        (void)prop;
        return true;
    }
}

template <typename Item>
void SettleTraitsDirectT(TypeTraits& traits, const Item& item, bool interior, bool noPadding, bool strictPromises)
{
    const auto* root = RootDecl(item);
    struct KindFlags
    {
        bool m_IsClosure = false;
        bool m_IsAsync = false;
        bool m_IsCUnion = false;
        bool m_IsCOpaque = false;
        bool m_IsCEnum = false;
        bool m_IsEnum = false;
    };
    const KindFlags k_Flags = [&]
    {
        KindFlags out;
        if constexpr (requires { item.m_Fields; })
        {
            out.m_IsClosure = root->m_Closure != nullptr;
            out.m_IsAsync = root->m_AsyncFn != nullptr;
            out.m_IsCUnion = root->m_CUnion;
            out.m_IsCOpaque = root->m_COpaque;
            out.m_IsCEnum = root->m_CEnum;
        }
        else
        {
            out.m_IsEnum = true;
            traits.m_Enumeration = true;
        }
        return out;
    }();
    traits.m_InteriorRoot = traits.m_InteriorRoot || interior;

    auto storage = Caps::Aggregate(traits.m_Destructor, traits.m_LinearRoot);
    traits.m_Results = false;
    traits.m_Linear = traits.m_LinearRoot;
    traits.m_ReleasedLinear = false;
    traits.m_Interior = traits.m_InteriorRoot;
    traits.m_MutableBorrows = false;
    traits.m_LoanDrop = k_Flags.m_IsAsync && traits.m_Borrows && !traits.m_NeverDrops;
    bool share = !traits.m_InteriorRoot;
    bool transfer = true;
    bool reloadSafe = !traits.m_Borrows && !k_Flags.m_IsClosure;
    bool plain = !k_Flags.m_IsEnum && !traits.m_Parametric && !traits.m_NeverDrops && !traits.m_Destructor &&
                 !k_Flags.m_IsCUnion && !k_Flags.m_IsCOpaque && !k_Flags.m_IsClosure && !k_Flags.m_IsAsync && noPadding;
    bool zeroValid = !k_Flags.m_IsEnum &&
                     (k_Flags.m_IsCEnum || (!traits.m_Parametric && !traits.m_NeverDrops && !traits.m_Destructor &&
                                            !k_Flags.m_IsCOpaque && !k_Flags.m_IsClosure && !k_Flags.m_IsAsync));

    EachField(item,
              [&](const Type& t)
              {
                  const Caps k_Fc = t.Caps();
                  traits.m_MutableBorrows = traits.m_MutableBorrows || k_Fc.m_MutableBorrows;
                  traits.m_LoanDrop = traits.m_LoanDrop || (!traits.m_NeverDrops && k_Fc.m_LoanDrop);
                  if (traits.m_NeverDrops)
                  {
                      storage.m_Copyable = storage.m_Copyable && k_Fc.m_Copyable;
                  }
                  else
                  {
                      storage.m_Copyable = storage.m_Copyable && k_Fc.m_Copyable;
                      storage.m_Cleanup = storage.m_Cleanup || k_Fc.m_Cleanup;
                  }
                  traits.m_Results = traits.m_Results || k_Fc.m_Results;
                  traits.m_Linear =
                      traits.m_Linear || (!traits.m_NeverDrops && k_Fc.m_Linear && !DropFnReleases(traits, t));
                  traits.m_ReleasedLinear =
                      traits.m_ReleasedLinear ||
                      (!traits.m_NeverDrops && ((k_Fc.m_Linear && DropFnReleases(traits, t)) || k_Fc.m_ReleasedLinear));
                  traits.m_Interior = traits.m_Interior || k_Fc.m_Interior;
                  share = share && k_Fc.m_Share;
                  transfer = transfer && k_Fc.m_Transfer;
                  reloadSafe = reloadSafe && k_Fc.m_ReloadSafe;
                  plain = plain && k_Fc.m_Plain;
                  zeroValid = zeroValid && (k_Flags.m_IsCEnum || k_Fc.m_ZeroValid);
              });

    if (root->m_NotShare || traits.m_InteriorRoot)
    {
        share = false;
    }
    else if constexpr (requires { item.m_AsyncFn; })
    {
        if (root->m_AsyncFn)
        {
            share = AsyncMarkerSatisfied(item, CapProp::Share);
        }
        else if (root->m_UnsafeShare)
        {
            share = OverrideSatisfied(root->m_ShareNeeds, item.m_InstanceArgs);
        }
    }
    else if (root->m_UnsafeShare)
    {
        share = OverrideSatisfied(root->m_ShareNeeds, item.m_InstanceArgs);
    }

    if (root->m_NotTransfer)
    {
        transfer = false;
    }
    else if constexpr (requires { item.m_AsyncFn; })
    {
        if (root->m_AsyncFn)
        {
            transfer = AsyncMarkerSatisfied(item, CapProp::Transfer);
        }
        else if (root->m_UnsafeTransfer)
        {
            transfer = OverrideSatisfied(root->m_TransferNeeds, item.m_InstanceArgs);
        }
    }
    else if (root->m_UnsafeTransfer)
    {
        transfer = OverrideSatisfied(root->m_TransferNeeds, item.m_InstanceArgs);
    }

    if (root->m_NotReloadSafe || traits.m_Borrows || k_Flags.m_IsClosure)
    {
        reloadSafe = false;
    }
    else if (root->m_UnsafeReloadSafe)
    {
        reloadSafe = OverrideSatisfied(root->m_ReloadSafeNeeds, item.m_InstanceArgs);
    }

    if (root->m_NotCopy)
    {
        storage.m_Copyable = false;
        plain = false;
    }
    else if (strictPromises)
    {
        if (!CopyPromiseHolds(*root, item.m_InstanceArgs))
        {
            storage.m_Copyable = false;
        }
        if (!PlainPromiseHolds(*root, item.m_InstanceArgs))
        {
            plain = false;
        }
    }

    traits.m_Copyable = storage.m_Copyable;
    traits.m_Cleanup = storage.m_Cleanup;
    traits.m_Share = share;
    traits.m_Transfer = transfer;
    traits.m_ReloadSafe = reloadSafe;
    traits.m_Plain = plain;
    traits.m_ZeroValid = zeroValid;
}

template <typename Instance>
void ApplyFormulaEval(const Instance& instance, TypeTraits& traits, bool noPadding, bool strictPromises)
{
    const auto& decl = *instance.m_InstanceOf;
    const auto k_Vals = decl.m_CapFormulas.EvalAll(instance.m_InstanceArgs);
    traits.m_Destructor = decl.m_Destructor != nullptr;
    if constexpr (!requires { instance.m_Fields; })
    {
        traits.m_Enumeration = true;
    }
    traits.m_Copyable = !decl.m_NotCopy && k_Vals[static_cast<size_t>(CapProp::Copyable)];
    traits.m_Cleanup = k_Vals[static_cast<size_t>(CapProp::Cleanup)];
    traits.m_Results = k_Vals[static_cast<size_t>(CapProp::Results)];
    traits.m_LinearRoot = k_Vals[static_cast<size_t>(CapProp::LinearRoot)];
    traits.m_Linear = k_Vals[static_cast<size_t>(CapProp::Linear)];
    traits.m_ReleasedLinear = k_Vals[static_cast<size_t>(CapProp::ReleasedLinear)];
    traits.m_Interior = k_Vals[static_cast<size_t>(CapProp::Interior)];
    traits.m_MutableBorrows = k_Vals[static_cast<size_t>(CapProp::MutableBorrows)];
    traits.m_LoanDrop = k_Vals[static_cast<size_t>(CapProp::LoanDrop)];
    traits.m_Share = !decl.m_NotShare && k_Vals[static_cast<size_t>(CapProp::Share)];
    traits.m_Transfer = !decl.m_NotTransfer && k_Vals[static_cast<size_t>(CapProp::Transfer)];
    traits.m_ReloadSafe = !decl.m_NotReloadSafe && k_Vals[static_cast<size_t>(CapProp::ReloadSafe)];
    bool plain = !decl.m_NotCopy && !traits.m_Parametric && noPadding && k_Vals[static_cast<size_t>(CapProp::Plain)];
    if (plain)
    {
        EachField(instance,
                  [&](const Type& t)
                  {
                      plain = plain && t.Caps().m_Plain;
                  });
    }
    if (strictPromises)
    {
        if (!CopyPromiseHolds(decl, instance.m_InstanceArgs))
        {
            traits.m_Copyable = false;
        }
        if (!PlainPromiseHolds(decl, instance.m_InstanceArgs))
        {
            plain = false;
        }
    }
    traits.m_Plain = plain;
    traits.m_ZeroValid = !traits.m_Parametric && k_Vals[static_cast<size_t>(CapProp::ZeroValid)];
    if constexpr (requires { instance.m_Fields; })
    {
        ApplyInstanceOverrides(traits, decl);
    }
}

template <typename Instance>
void SettleInstanceTraitsImplT(const Instance& instance, TypeTraits& traits, bool noPadding, bool strictPromises)
{
    const auto& declaration = *instance.m_InstanceOf;
    if (declaration.m_CapFormulas.m_Valid)
    {
        ApplyFormulaEval(instance, traits, noPadding, strictPromises);
        return;
    }
    traits.m_Destructor = declaration.m_Destructor != nullptr;
    traits.m_LinearRoot = DeriveLinearRootT(instance, declaration.m_Linear);
    bool view = false;
    if constexpr (requires { instance.m_Fields; })
    {
        view = declaration.m_RefStruct;
        SettleTraitsDirectT(traits, instance, false, noPadding, strictPromises);
        ApplyInstanceOverrides(traits, declaration);
    }
    else
    {
        view = declaration.m_RefEnum;
        traits.m_Enumeration = true;
        SettleTraitsDirectT(traits, instance, false, false, strictPromises);
    }
    if (traits.m_Destructor && !view && !traits.m_NeverDrops)
    {
        traits.m_ReleasedLinear =
            traits.m_ReleasedLinear || std::ranges::any_of(instance.m_InstanceArgs, &Type::ContainsReleasedLinear);
    }
}

template <typename Item>
void SeedItemT(Item& item, bool interior, bool noPadding)
{
    auto& traits = *item.m_Type.m_Traits;
    if (item.m_InstanceOf)
    {
        traits.m_Destructor = item.m_InstanceOf->m_Destructor != nullptr;
    }
    if constexpr (requires { item.m_Tuple; })
    {
        if (item.m_Tuple)
        {
            traits.m_Borrows = false;
            item.m_RefStruct = false;
        }
    }
    else
    {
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
    if constexpr (requires { item.m_Fields; })
    {
        const auto* root = RootDecl(item);
        traits.m_Plain = !traits.m_Parametric && !traits.m_NeverDrops && !traits.m_Destructor && !root->m_CUnion &&
                         !root->m_COpaque && !root->m_Closure && !root->m_AsyncFn && noPadding;
        traits.m_ZeroValid = root->m_CEnum || (!traits.m_Parametric && !traits.m_NeverDrops && !traits.m_Destructor &&
                                               !root->m_COpaque && !root->m_Closure && !root->m_AsyncFn);
    }
    else
    {
        traits.m_Plain = false;
        traits.m_ZeroValid = false;
    }
}

template <typename Item>
auto EvaluatePropT(Item& item, CapProp prop, bool interior, bool noPadding, bool strictPromises) -> bool
{
    auto& traits = *item.m_Type.m_Traits;
    const auto* root = RootDecl(item);
    bool next = false;
    switch (prop)
    {
    case CapProp::LinearRoot:
        if (item.m_InstanceOf)
        {
            next = DeriveLinearRootT(item, item.m_InstanceOf->m_Linear);
        }
        else
        {
            next = item.m_Linear;
        }
        break;
    case CapProp::Borrows:
        if constexpr (requires { item.m_Tuple; })
        {
            if (item.m_Tuple)
            {
                next = std::ranges::any_of(item.m_Fields,
                                           [](const Field& f)
                                           {
                                               return f.m_Type.ContainsBorrow();
                                           });
                item.m_RefStruct = next;
            }
            else
            {
                next = traits.m_Borrows;
            }
        }
        else
        {
            next = traits.m_Borrows;
        }
        break;
    case CapProp::Copyable:
        if constexpr (requires { item.m_Fields; })
        {
            if (root->m_ClosureOnce || root->m_AsyncFn)
            {
                next = false;
                break;
            }
        }
        if (root->m_NotCopy || traits.m_Destructor || traits.m_LinearRoot ||
            (strictPromises && root->m_PublicSymbol && !IsTupleDecl(*root) && !root->m_PromisedCopy &&
             !root->m_PromisedPlain))
        {
            next = false;
        }
        else
        {
            next = true;
            EachField(item,
                      [&](const Type& t)
                      {
                          next = next && t.Copyable();
                      });
            if (strictPromises && !CopyPromiseHolds(*root, item.m_InstanceArgs))
            {
                next = false;
            }
        }
        break;
    case CapProp::Cleanup:
        if constexpr (requires { item.m_Fields; })
        {
            if (root->m_AsyncFn)
            {
                next = true;
                break;
            }
        }
        if (traits.m_Destructor)
        {
            next = true;
        }
        else if (traits.m_NeverDrops)
        {
            next = false;
        }
        else
        {
            next = false;
            EachField(item,
                      [&](const Type& t)
                      {
                          next = next || t.NeedsCleanup();
                      });
        }
        break;
    case CapProp::Results:
        EachField(item,
                  [&](const Type& t)
                  {
                      next = next || t.ContainsResult();
                  });
        break;
    case CapProp::Linear:
        if constexpr (requires { item.m_Fields; })
        {
            if (root->m_AsyncFn)
            {
                next = false;
                break;
            }
        }
        if (traits.m_LinearRoot)
        {
            next = true;
        }
        else if (traits.m_NeverDrops)
        {
            next = false;
        }
        else
        {
            EachField(item,
                      [&](const Type& t)
                      {
                          next = next || (t.ContainsLinear() && !DropFnReleases(traits, t));
                      });
        }
        break;
    case CapProp::ReleasedLinear:
        if constexpr (requires { item.m_Fields; })
        {
            if (root->m_AsyncFn)
            {
                next = true;
                break;
            }
        }
        if (traits.m_NeverDrops)
        {
            next = false;
        }
        else
        {
            EachField(item,
                      [&](const Type& t)
                      {
                          next =
                              next || (t.ContainsLinear() && DropFnReleases(traits, t)) || t.ContainsReleasedLinear();
                      });
            if (traits.m_Destructor && !IsViewType(item) && item.m_InstanceOf)
            {
                next = next || std::ranges::any_of(item.m_InstanceArgs, &Type::ContainsReleasedLinear);
            }
        }
        break;
    case CapProp::Interior:
        next = traits.m_InteriorRoot || interior;
        EachField(item,
                  [&](const Type& t)
                  {
                      next = next || t.ContainsInteriorMut();
                  });
        break;
    case CapProp::MutableBorrows:
        EachField(item,
                  [&](const Type& t)
                  {
                      next = next || t.ContainsMutableBorrow();
                  });
        break;
    case CapProp::LoanDrop:
        if (!traits.m_NeverDrops)
        {
            if constexpr (requires { item.m_Fields; })
            {
                if (root->m_AsyncFn && traits.m_Borrows)
                {
                    next = true;
                    break;
                }
            }
            EachField(item,
                      [&](const Type& t)
                      {
                          next = next || t.DropReadsLoans();
                      });
        }
        break;
    case CapProp::Share:
        if (root->m_NotShare || traits.m_InteriorRoot || interior)
        {
            next = false;
        }
        else if constexpr (requires { item.m_AsyncFn; })
        {
            if (root->m_AsyncFn)
            {
                next = AsyncMarkerSatisfied(item, CapProp::Share);
            }
            else if (root->m_UnsafeShare)
            {
                next = OverrideSatisfied(root->m_ShareNeeds, item.m_InstanceArgs);
            }
            else
            {
                next = true;
                EachField(item,
                          [&](const Type& t)
                          {
                              next = next && t.Caps().m_Share;
                          });
            }
        }
        else if (root->m_UnsafeShare)
        {
            next = OverrideSatisfied(root->m_ShareNeeds, item.m_InstanceArgs);
        }
        else
        {
            next = true;
            EachField(item,
                      [&](const Type& t)
                      {
                          next = next && t.Caps().m_Share;
                      });
        }
        break;
    case CapProp::Transfer:
        if (root->m_NotTransfer)
        {
            next = false;
        }
        else if constexpr (requires { item.m_AsyncFn; })
        {
            if (root->m_AsyncFn)
            {
                next = AsyncMarkerSatisfied(item, CapProp::Transfer);
            }
            else if (root->m_UnsafeTransfer)
            {
                next = OverrideSatisfied(root->m_TransferNeeds, item.m_InstanceArgs);
            }
            else
            {
                next = true;
                EachField(item,
                          [&](const Type& t)
                          {
                              next = next && t.Caps().m_Transfer;
                          });
            }
        }
        else if (root->m_UnsafeTransfer)
        {
            next = OverrideSatisfied(root->m_TransferNeeds, item.m_InstanceArgs);
        }
        else
        {
            next = true;
            EachField(item,
                      [&](const Type& t)
                      {
                          next = next && t.Caps().m_Transfer;
                      });
        }
        break;
    case CapProp::ReloadSafe:
    {
        const bool k_IsClosure = [&]
        {
            if constexpr (requires { item.m_Fields; })
            {
                return root->m_Closure != nullptr;
            }
            return false;
        }();
        if (root->m_NotReloadSafe || traits.m_Borrows || k_IsClosure)
        {
            next = false;
        }
        else if (root->m_UnsafeReloadSafe)
        {
            next = OverrideSatisfied(root->m_ReloadSafeNeeds, item.m_InstanceArgs);
        }
        else
        {
            next = true;
            EachField(item,
                      [&](const Type& t)
                      {
                          next = next && t.Caps().m_ReloadSafe;
                      });
        }
        break;
    }
    case CapProp::Plain:
        if constexpr (requires { item.m_Fields; })
        {
            if (root->m_NotCopy || !noPadding || traits.m_Parametric || traits.m_NeverDrops || traits.m_Destructor ||
                root->m_CUnion || root->m_COpaque || root->m_Closure || root->m_AsyncFn ||
                (strictPromises && root->m_PublicSymbol && !IsTupleDecl(*root) && !root->m_PromisedPlain))
            {
                next = false;
            }
            else
            {
                next = true;
                EachField(item,
                          [&](const Type& t)
                          {
                              next = next && t.Caps().m_Plain;
                          });
                if (strictPromises && !PlainPromiseHolds(*root, item.m_InstanceArgs))
                {
                    next = false;
                }
            }
        }
        else
        {
            next = false;
        }
        break;
    case CapProp::ZeroValid:
        if constexpr (requires { item.m_Fields; })
        {
            if (root->m_CEnum)
            {
                next = true;
            }
            else if (traits.m_Parametric || traits.m_NeverDrops || traits.m_Destructor || root->m_COpaque ||
                     root->m_Closure || root->m_AsyncFn)
            {
                next = false;
            }
            else
            {
                next = true;
                EachField(item,
                          [&](const Type& t)
                          {
                              next = next && t.Caps().m_ZeroValid;
                          });
            }
        }
        else
        {
            next = false;
        }
        break;
    case CapProp::NullableZeroValid:
    case CapProp::Count:
        return false;
    }

    const bool k_Old = GetTraitProp(traits, prop);
    if (k_Old != next)
    {
        SetTraitProp(traits, prop, next);
        return true;
    }
    return false;
}

template <typename Item>
auto MarkerOverrideIsRedundantImplT(const Item& item, CapProp prop) -> bool
{
    const std::vector<uint8_t>* needs = nullptr;
    if (prop == CapProp::Share)
    {
        if (!item.m_UnsafeShare || item.m_NotShare)
        {
            return false;
        }
        needs = &item.m_ShareNeeds;
    }
    else if (prop == CapProp::Transfer)
    {
        if (!item.m_UnsafeTransfer || item.m_NotTransfer)
        {
            return false;
        }
        needs = &item.m_TransferNeeds;
    }
    else if (prop == CapProp::ReloadSafe)
    {
        if (!item.m_UnsafeReloadSafe || item.m_NotReloadSafe)
        {
            return false;
        }
        needs = &item.m_ReloadSafeNeeds;
    }
    else
    {
        return false;
    }
    if (item.m_Type.m_Traits && item.m_Type.m_Traits->m_InteriorRoot && prop == CapProp::Share)
    {
        return false;
    }
    if constexpr (requires { item.m_AsyncFn; })
    {
        if (item.m_AsyncFn)
        {
            return false;
        }
        if (prop == CapProp::ReloadSafe &&
            ((item.m_Type.m_Traits && item.m_Type.m_Traits->m_Borrows) || item.m_RefStruct || item.m_Closure))
        {
            return false;
        }
    }
    else
    {
        if (prop == CapProp::ReloadSafe &&
            ((item.m_Type.m_Traits && item.m_Type.m_Traits->m_Borrows) || item.m_RefEnum))
        {
            return false;
        }
    }
    bool ok = true;
    EachField(item,
              [&](const Type& f)
              {
                  if (ok && !TypeHoldsStructuralMarker(f, prop, item.m_Generics, *needs, item.m_Type.m_Name.Str()))
                  {
                      ok = false;
                  }
              });
    return ok;
}

} // namespace

auto DeriveLinearRoot(const Structure& instance, bool declaredLinear) -> bool
{
    return DeriveLinearRootT(instance, declaredLinear);
}

auto DeriveLinearRoot(const Enumeration& instance, bool declaredLinear) -> bool
{
    return DeriveLinearRootT(instance, declaredLinear);
}

void SettleTraitsDirect(TypeTraits& traits, const Structure& item, bool interior, bool noPadding, bool strictPromises)
{
    SettleTraitsDirectT(traits, item, interior, noPadding, strictPromises);
}

void SettleTraitsDirect(TypeTraits& traits, const Enumeration& item, bool interior, bool noPadding, bool strictPromises)
{
    SettleTraitsDirectT(traits, item, interior, noPadding, strictPromises);
}

void SettleInstanceTraitsImpl(const Structure& instance, TypeTraits& traits, bool noPadding, bool strictPromises)
{
    SettleInstanceTraitsImplT(instance, traits, noPadding, strictPromises);
}

void SettleInstanceTraitsImpl(const Enumeration& instance, TypeTraits& traits, bool noPadding, bool strictPromises)
{
    SettleInstanceTraitsImplT(instance, traits, noPadding, strictPromises);
}

void SeedItem(Structure& item, bool interior, bool noPadding)
{
    SeedItemT(item, interior, noPadding);
}

void SeedItem(Enumeration& item, bool interior, bool noPadding)
{
    SeedItemT(item, interior, noPadding);
}

auto EvaluateProp(Structure& item, CapProp prop, bool interior, bool noPadding, bool strictPromises) -> bool
{
    return EvaluatePropT(item, prop, interior, noPadding, strictPromises);
}

auto EvaluateProp(Enumeration& item, CapProp prop, bool interior, bool noPadding, bool strictPromises) -> bool
{
    return EvaluatePropT(item, prop, interior, noPadding, strictPromises);
}

auto MarkerOverrideIsRedundantImpl(const Structure& item, CapProp prop) -> bool
{
    return MarkerOverrideIsRedundantImplT(item, prop);
}

auto MarkerOverrideIsRedundantImpl(const Enumeration& item, CapProp prop) -> bool
{
    return MarkerOverrideIsRedundantImplT(item, prop);
}

} // namespace Agni::CapabilityDetail
