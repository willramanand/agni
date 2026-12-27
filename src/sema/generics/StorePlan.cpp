#include "sema/generics/StorePlan.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorePlan.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"

namespace Agni
{

namespace
{
// SA.12: whether `text` holds the identifier `name` as a whole token (`Fn():
// T`, `T.Item`).
auto NamesToken(std::string_view text, std::string_view name) -> bool
{
    const auto k_Word = [](char c)
    {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    };
    for (size_t at = text.find(name); at != std::string_view::npos; at = text.find(name, at + 1))
    {
        const size_t k_End = at + name.size();
        if ((at == 0 || !k_Word(text[at - 1])) && (k_End == text.size() || !k_Word(text[k_End])))
        {
            return true;
        }
    }
    return false;
}
// SA.12 (D-C314, D-C315): whether a parameter typed `t` may hand the callee a
// value of the ref type parameter `name`: `t` mentions it (also as a borrowing
// projection `name.X`; owned projections cannot hold borrows), a bounded or
// unknown type parameter (an `Fn(): T` bound), an interface type naming it, or
// a parametric aggregate whose fields/variants may deliver it. Bare fn pointers
// carry no captures or loans and never deliver a loan of `name`. Conservative:
// a false positive only refuses more. `strict` (a dest referent): only `name`
// itself, no other parameter, counts.
auto MayDeliver(const Program& program, const Type& t, const Function& f, std::string_view name, bool strict,
                std::set<std::string>& seen) -> bool
{
    if (t.m_Form == Type::Form::Parameter)
    {
        const std::string_view k_Text = t.m_Name.Str();
        if (k_Text == name)
        {
            return true;
        }
        if (NamesToken(k_Text, name))
        {
            // SA.12 (FR-888): an owned associated projection (`P.Api` for plain
            // `type Api;`) cannot hold a borrow (CheckAssociatedOwnership), so it
            // can neither deliver nor store a loan of `P`. Async `.Op`
            // projections remain conservative (may capture `ref Self`).
            return k_Text.ends_with(".Op") || k_Text.find('.') == std::string_view::npos || !t.m_Traits ||
                   t.BorrowParameter();
        }
        if (strict)
        {
            return false;
        }
        const auto k_Found = std::find_if(f.m_Generics.begin(), f.m_Generics.end(),
                                          [&](const GenericParam& g)
                                          {
                                              return g.m_Name == k_Text;
                                          });
        if (k_Found == f.m_Generics.end())
        {
            return true;
        }
        if (!seen.insert("param:" + std::string(k_Text)).second)
        {
            return false;
        }
        const auto k_CheckFnType = [&](const Type& boundType) -> bool
        {
            if (boundType.m_Params)
            {
                for (const auto& param : *boundType.m_Params)
                {
                    if (MayDeliver(program, param, f, name, false, seen))
                    {
                        return true;
                    }
                }
            }
            return (boundType.m_Element && MayDeliver(program, *boundType.m_Element, f, name, false, seen)) ||
                   (boundType.m_Error && MayDeliver(program, *boundType.m_Error, f, name, false, seen));
        };
        if ((k_Found->m_FnBound && k_CheckFnType(*k_Found->m_FnBound)) ||
            (k_Found->m_FnSignature && k_CheckFnType(*k_Found->m_FnSignature)))
        {
            return true;
        }
        if (std::ranges::any_of(k_Found->m_Bounds,
                                [&](const std::string& bound)
                                {
                                    return NamesToken(bound, name);
                                }))
        {
            return true;
        }
        for (const auto& args : k_Found->m_BoundArgs)
        {
            if (args && std::ranges::any_of(*args,
                                            [&](const TypeArgument& arg)
                                            {
                                                return MayDeliver(program, arg.m_Type, f, name, false, seen);
                                            }))
            {
                return true;
            }
        }
        for (const auto& args : k_Found->m_InterfaceArgs)
        {
            if (std::ranges::any_of(args,
                                    [&](const Type& arg)
                                    {
                                        return MayDeliver(program, arg, f, name, false, seen);
                                    }))
            {
                return true;
            }
        }
        return false;
    }
    if (t.m_Form == Type::Form::FnPointer)
    {
        return false;
    }
    if (t.m_Form == Type::Form::Interface && NamesToken(t.m_Name.Str(), name))
    {
        return true;
    }
    if (t.m_Form == Type::Form::Named && t.m_Traits && t.m_Traits->m_Parametric)
    {
        if (!seen.insert(t.m_Name.Str()).second)
        {
            return false;
        }
        if (program.m_Structures)
        {
            if (const auto k_S = program.m_Structures->find(t.m_Name); k_S != program.m_Structures->end())
            {
                const Structure* s = k_S->second;
                if (s->m_InstanceOf && s->m_Fields.size() < s->m_InstanceOf->m_Fields.size())
                {
                    return true;
                }
                return std::ranges::any_of(s->m_Fields,
                                           [&](const Field& field)
                                           {
                                               return MayDeliver(program, field.m_Type, f, name, strict, seen);
                                           });
            }
        }
        if (program.m_Enumerations)
        {
            if (const auto k_E = program.m_Enumerations->find(t.m_Name); k_E != program.m_Enumerations->end())
            {
                const Enumeration* e = k_E->second;
                if (e->m_InstanceOf && e->m_Variants.size() < e->m_InstanceOf->m_Variants.size())
                {
                    return true;
                }
                return std::ranges::any_of(e->m_Variants,
                                           [&](const Variant& variant)
                                           {
                                               return std::ranges::any_of(variant.m_Fields,
                                                                          [&](const Field& field)
                                                                          {
                                                                              return MayDeliver(program, field.m_Type,
                                                                                                f, name, strict, seen);
                                                                          });
                                           });
            }
        }
        return true;
    }
    if (t.m_Params)
    {
        for (const auto& param : *t.m_Params)
        {
            if (MayDeliver(program, param, f, name, strict, seen))
            {
                return true;
            }
        }
    }
    return (t.m_Element && MayDeliver(program, *t.m_Element, f, name, strict, seen)) ||
           (t.m_Error && MayDeliver(program, *t.m_Error, f, name, strict, seen));
}
// R4-5 (D1023): whether a value of `t` has a reference position a source of the
// type parameter `generic` coerces into: an `&mut FnMut` / `&Fn` view for an
// `Fn`-family bound, an interface view for another bound. Walks fields,
// payloads and type arguments (`ArenaList<&mut FnMut>`).
auto HoldsView(const Program& program, const Type& t, const GenericParam& generic, std::set<std::string>& seen) -> bool
{
    if (!t.ContainsBorrow())
    {
        return false;
    }
    if (t.Reference() && t.m_Element)
    {
        const Type& view = *t.m_Element;
        if (view.FnInterface()
                ? generic.m_FnBound.HasValue()
                : view.m_Form == Type::Form::Interface && !generic.m_FnBound && !generic.m_Bounds.empty())
        {
            return true;
        }
    }
    if (t.m_Params)
    {
        for (const auto& param : *t.m_Params)
        {
            if (HoldsView(program, param, generic, seen))
            {
                return true;
            }
        }
    }
    if ((t.m_Element && HoldsView(program, *t.m_Element, generic, seen)) ||
        (t.m_Error && HoldsView(program, *t.m_Error, generic, seen)))
    {
        return true;
    }
    if (t.m_Form != Type::Form::Named || !seen.insert(t.m_Name.Str()).second)
    {
        return false;
    }
    // An instance keeps its arguments beside the fields (`ArenaList<T>` holds raw
    // `T?*`).
    const auto k_AnyType = [&](const std::vector<Type>& types)
    {
        return std::ranges::any_of(types,
                                   [&](const Type& x)
                                   {
                                       return HoldsView(program, x, generic, seen);
                                   });
    };
    const auto k_AnyField = [&](const std::vector<Field>& fields)
    {
        return std::ranges::any_of(fields,
                                   [&](const Field& field)
                                   {
                                       return HoldsView(program, field.m_Type, generic, seen);
                                   });
    };
    if (const auto k_S = program.m_Structures->find(t.m_Name); k_S != program.m_Structures->end())
    {
        return k_AnyType(k_S->second->m_InstanceArgs) || k_AnyField(k_S->second->m_Fields);
    }
    if (const auto k_E = program.m_Enumerations->find(t.m_Name); k_E != program.m_Enumerations->end())
    {
        return k_AnyType(k_E->second->m_InstanceArgs) || std::ranges::any_of(k_E->second->m_Variants,
                                                                             [&](const auto& v)
                                                                             {
                                                                                 return k_AnyField(v.m_Fields);
                                                                             });
    }
    return false;
}
} // namespace
// SA.12 (D-C314): the store plan of `f`, from its declared signature only (no
// names): per
// `&mut` parameter whose referent is (exact) or mentions a ref type parameter
// `T`, the other parameters that may deliver a `T`.
auto BuildStorePlan(const Program& program, const Function& f, const Type* bound) -> StorePlan
{
    // A Fn bound uses the enclosing function's generic parameters. Its own
    // parameters occupy slots 1..n at the call, just like a direct call of a
    // capturing closure.
    const size_t k_Begin = bound ? 1 : 0;
    const size_t k_End = bound ? bound->m_Params->size() + 1 : f.m_Parameters.size();
    const auto k_Parameter = [&](size_t i) -> const Type&
    {
        return bound ? (*bound->m_Params)[i - 1] : f.m_Parameters[i].m_Type;
    };
    std::vector<StoreInto> plan;
    for (size_t d = k_Begin; d < k_End; ++d)
    {
        const auto& type = k_Parameter(d);
        if (type.m_Form != Type::Form::MutableReference)
        {
            continue;
        }
        const Type& referent = *type.m_Element;
        for (const auto& generic : f.m_Generics)
        {
            // An `Fn`-family bound implies `ref` (spec 6), seen on the parameter's
            // type.
            if (!generic.m_Ref && !generic.m_Type.BorrowParameter())
            {
                continue;
            }
            const auto k_Named = [&](const Type& t)
            {
                return t.m_Form == Type::Form::Parameter && t.m_Name.Str() == generic.m_Name;
            };
            const bool k_Exact = k_Named(referent);
            std::set<std::string> destSeen;
            const bool k_Mentions = k_Exact || MayDeliver(program, referent, f, generic.m_Name, true, destSeen);
            // R4-5 (D1023): a container store: `d: &mut R`, `R` borrow-carrying and
            // not `T` itself, that can hold a value built from `T`: it mentions `T`
            // (`Bag<T>`) or has a reference position `T`'s sources coerce into
            // (`Graph` holding `&mut FnMut` views). Takes the loans of every source
            // that mentions `T` anywhere (`whole`). A borrow- carrying `R` that
            // cannot hold one (`Tokens{text: &i32}`) is no store.
            std::set<std::string> seen;
            const bool k_Container =
                !k_Exact && referent.ContainsBorrow() && (k_Mentions || HoldsView(program, referent, generic, seen));
            if (!k_Mentions && !k_Container)
            {
                continue;
            }
            StoreInto entry{{}, d, k_Exact};
            entry.m_Whole = k_Container;
            for (size_t s = k_Begin; s < k_End; ++s)
            {
                const auto& source = k_Parameter(s);
                std::set<std::string> sourceSeen;
                if (s == d || !MayDeliver(program, source, f, generic.m_Name, false, sourceSeen))
                {
                    continue;
                }
                // A container store has no position map either way: every loan a source
                // carries (by value: `T`, `&mut F`, `T?`) may land anywhere in `*d`.
                auto kind = StoreInto::Kind::Other;
                if (k_Container || (k_Exact && k_Named(source)))
                {
                    kind = StoreInto::Kind::Value;
                }
                else if (k_Exact && source.Reference() && k_Named(*source.m_Element))
                {
                    kind = StoreInto::Kind::Referent;
                }
                entry.m_Sources.push_back({s, kind});
            }
            if (!entry.m_Sources.empty())
            {
                plan.push_back(std::move(entry));
            }
        }
    }
    if (plan.empty())
    {
        return nullptr;
    }
    return std::make_shared<const std::vector<StoreInto>>(std::move(plan));
}

} // namespace Agni
