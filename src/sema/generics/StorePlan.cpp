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
    const auto word = [](char c)
    {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    };
    for (size_t at = text.find(name); at != std::string_view::npos; at = text.find(name, at + 1))
    {
        const size_t end = at + name.size();
        if ((at == 0 || !word(text[at - 1])) && (end == text.size() || !word(text[end])))
        {
            return true;
        }
    }
    return false;
}
// SA.12 (D-C314, D-C315): whether a parameter typed `t` may hand the callee a
// value of the ref type parameter `name`: `t` mentions it (also as `name.X`), a
// bounded or unknown type parameter (an `Fn(): T` bound), an interface / fn
// type naming it, or is a parametric aggregate (no position map: counts).
// Conservative: a false positive only refuses more. `strict` (a dest referent):
// only `name` itself, no other parameter, counts.
auto MayDeliver(const Type& t, const Function& f, std::string_view name, bool strict = false) -> bool
{
    if (t.form == Type::Parameter)
    {
        const std::string_view text = t.name.str();
        if (NamesToken(text, name))
        {
            return true;
        }
        const auto found = std::find_if(f.generics.begin(), f.generics.end(),
                                        [&](const GenericParam& g)
                                        {
                                            return g.name == text;
                                        });
        return !strict && (found == f.generics.end() || !found->bounds.empty());
    }
    if ((t.form == Type::Interface || t.form == Type::FnPointer) && NamesToken(t.name.str(), name))
    {
        return true;
    }
    if (t.traits && t.traits->parametric)
    {
        return true;
    }
    if (t.params)
    {
        for (const auto& param : *t.params)
        {
            if (MayDeliver(param, f, name, strict))
            {
                return true;
            }
        }
    }
    return (t.element && MayDeliver(*t.element, f, name, strict)) || (t.error && MayDeliver(*t.error, f, name, strict));
}
// R4-5 (D1023): whether a value of `t` has a reference position a source of the
// type parameter `generic` coerces into: an `&mut FnMut` / `&Fn` view for an
// `Fn`-family bound, an interface view for another bound. Walks fields,
// payloads and type arguments (`ArenaList<&mut FnMut>`).
auto HoldsView(const Program& program, const Type& t, const GenericParam& generic, std::set<std::string>& seen) -> bool
{
    if (!t.contains_borrow())
    {
        return false;
    }
    if (t.reference() && t.element)
    {
        const Type& view = *t.element;
        if (view.fn_interface() ? generic.fn_bound.has_value()
                                : view.form == Type::Interface && !generic.fn_bound && !generic.bounds.empty())
        {
            return true;
        }
    }
    if (t.params)
    {
        for (const auto& param : *t.params)
        {
            if (HoldsView(program, param, generic, seen))
            {
                return true;
            }
        }
    }
    if ((t.element && HoldsView(program, *t.element, generic, seen)) ||
        (t.error && HoldsView(program, *t.error, generic, seen)))
    {
        return true;
    }
    if (t.form != Type::Named || !seen.insert(t.name.str()).second)
    {
        return false;
    }
    // An instance keeps its arguments beside the fields (`ArenaList<T>` holds raw
    // `T?*`).
    const auto any_type = [&](const std::vector<Type>& types)
    {
        return std::ranges::any_of(types,
                                   [&](const Type& x)
                                   {
                                       return HoldsView(program, x, generic, seen);
                                   });
    };
    const auto any_field = [&](const std::vector<Field>& fields)
    {
        return std::ranges::any_of(fields,
                                   [&](const Field& field)
                                   {
                                       return HoldsView(program, field.type, generic, seen);
                                   });
    };
    if (auto s = program.structures->find(t.name); s != program.structures->end())
    {
        return any_type(s->second->instance_args) || any_field(s->second->fields);
    }
    if (auto e = program.enumerations->find(t.name); e != program.enumerations->end())
    {
        return any_type(e->second->instance_args) || std::ranges::any_of(e->second->variants,
                                                                         [&](const auto& v)
                                                                         {
                                                                             return any_field(v.fields);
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
    const size_t begin = bound ? 1 : 0;
    const size_t end = bound ? bound->params->size() + 1 : f.parameters.size();
    const auto parameter = [&](size_t i) -> const Type&
    {
        return bound ? (*bound->params)[i - 1] : f.parameters[i].type;
    };
    std::vector<StoreInto> plan;
    for (size_t d = begin; d < end; ++d)
    {
        const auto& type = parameter(d);
        if (type.form != Type::MutableReference)
        {
            continue;
        }
        const Type& referent = *type.element;
        for (const auto& generic : f.generics)
        {
            // An `Fn`-family bound implies `ref` (spec 6), seen on the parameter's
            // type.
            if (!generic.ref && !generic.type.borrow_parameter())
            {
                continue;
            }
            const auto named = [&](const Type& t)
            {
                return t.form == Type::Parameter && t.name.str() == generic.name;
            };
            const bool exact = named(referent);
            const bool mentions = exact || MayDeliver(referent, f, generic.name, true);
            // R4-5 (D1023): a container store: `d: &mut R`, `R` borrow-carrying and
            // not `T` itself, that can hold a value built from `T`: it mentions `T`
            // (`Bag<T>`) or has a reference position `T`'s sources coerce into
            // (`Graph` holding `&mut FnMut` views). Takes the loans of every source
            // that mentions `T` anywhere (`whole`). A borrow- carrying `R` that
            // cannot hold one (`Tokens{text: &i32}`) is no store.
            std::set<std::string> seen;
            const bool container =
                !exact && referent.contains_borrow() && (mentions || HoldsView(program, referent, generic, seen));
            if (!mentions && !container)
            {
                continue;
            }
            StoreInto entry{{}, d, exact};
            entry.whole = container;
            for (size_t s = begin; s < end; ++s)
            {
                const auto& source = parameter(s);
                if (s == d || !MayDeliver(source, f, generic.name))
                {
                    continue;
                }
                // A container store has no position map either way: every loan a source
                // carries (by value: `T`, `&mut F`, `T?`) may land anywhere in `*d`.
                auto kind = StoreInto::Other;
                if (container || (exact && named(source)))
                {
                    kind = StoreInto::Value;
                }
                else if (exact && source.reference() && named(*source.element))
                {
                    kind = StoreInto::Referent;
                }
                entry.sources.push_back({s, kind});
            }
            if (!entry.sources.empty())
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
