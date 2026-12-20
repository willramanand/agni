#include "sema/associated_types.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_context.h"
#include "sema/generics/bound_diagnostics.h"
#include "sema/generics/interface_bounds.h"
#include "sema/generics/marker_bounds.h"
#include "sema/generics/parameter_lookup.h"
#include "sema/generics/parameters.h"
#include "sema/generics/plain_bounds.h"
#include "sema/generics/structural_bounds.h"
#include "sema/instance_types.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/substitution.h"
#include "sema/types/resolve.h"

namespace Agni
{

Type projection_type(const Type& parameter, const std::string& name, bool borrows, bool copies, bool plain, bool share,
                     bool transfer, bool reload_safe)
{
    Type projection{parameter.name.str() + "." + name};
    projection.form = Type::Parameter;
    projection.parameter_scope = parameter.parameter_scope;
    projection.traits = std::make_shared<TypeTraits>();
    projection.traits->copyable = copies || plain;
    projection.traits->plain = plain;
    projection.traits->share = share;
    projection.traits->transfer = transfer;
    projection.traits->reload_safe = reload_safe;
    projection.traits->zero_valid = false;
    if (borrows)
    {
        // D124 + D760: one opaque loan set, exclusive (a `&mut` may hide inside)
        // unless Copy.
        projection.traits->borrows = true;
        projection.traits->mutable_borrows = !(copies || plain);
    }
    return projection;
}
bool associated_copies(const AssociatedType& a)
{
    return !a.bound.empty() && std::ranges::any_of(a.bound.front().bounds,
                                                   [](const auto& b)
                                                   {
                                                       return b == "Copy" || b == "Plain";
                                                   });
}
std::optional<std::pair<std::string, std::string>> projection_parts(const Type& t)
{
    if (t.form != Type::Parameter)
    {
        return std::nullopt;
    }
    const std::string name = t.name.str();
    const auto dot = name.find('.');
    if (dot == std::string::npos)
    {
        return std::nullopt;
    }
    return std::pair{name.substr(0, dot), name.substr(dot + 1)};
}
Type project_associated(Program& program, const GenericParam& parameter, const Type& argument, const Type& projection)
{
    const auto parts = projection_parts(projection);
    if (!parts)
    {
        return projection;
    }
    if (argument.form == Type::Parameter)
    {
        if (parts->second == "Output")
        {
            if (const auto arg_parts = projection_parts(argument); arg_parts && arg_parts->second.ends_with(".Op"))
            {
                const auto method = arg_parts->second.substr(0, arg_parts->second.size() - 3);
                Type resolved;
                bool found_op = false;
                EachNamedParameter(
                    ActiveTypeParameters(program), arg_parts->first,
                    [&](const GenericParam& base)
                    {
                        for (size_t j = 0; j < base.interfaces.size() && !found_op; ++j)
                        {
                            const auto& [owner, interface] = base.interfaces[j];
                            const std::vector<Type>* written =
                                j < base.interface_args.size() ? &base.interface_args[j] : nullptr;
                            for (const auto& r : interface->requirements)
                            {
                                if (r.name != method || !r.async_function)
                                {
                                    continue;
                                }
                                auto map_assoc = [&](const auto& self, const Type& t) -> Type
                                {
                                    if (t.form == Type::Named)
                                    {
                                        if (t.name == "Self")
                                        {
                                            return base.type;
                                        }
                                        if (t.name.starts_with("Self."))
                                        {
                                            const auto sub = t.name.str().substr(5);
                                            const auto q =
                                                std::ranges::find_if(base.projections,
                                                                     [&](const GenericParam& qp)
                                                                     {
                                                                         return qp.name == base.name + "." + sub;
                                                                     });
                                            if (q != base.projections.end())
                                            {
                                                return q->type;
                                            }
                                            const bool is_ref = std::ranges::any_of(interface->types,
                                                                                    [&](const auto& a)
                                                                                    {
                                                                                        return a.name == sub && a.ref;
                                                                                    });
                                            const bool is_cp =
                                                std::ranges::any_of(interface->types,
                                                                    [&](const auto& a)
                                                                    {
                                                                        return a.name == sub && associated_copies(a);
                                                                    });
                                            return projection_type(base.type, sub, is_ref, is_cp);
                                        }
                                        for (size_t gi = 0; gi < interface->generics.size(); ++gi)
                                        {
                                            if (t.name == interface->generics[gi].name)
                                            {
                                                if (written && gi < written->size())
                                                {
                                                    return (*written)[gi];
                                                }
                                                if (interface->generics[gi].default_type)
                                                {
                                                    return self(self, *interface->generics[gi].default_type);
                                                }
                                            }
                                        }
                                        return owner ? ResolveType(program, *owner, t, base.span) : t;
                                    }
                                    if (!t.element || t.signature_leaf())
                                    {
                                        return t;
                                    }
                                    auto elem = self(self, *t.element);
                                    if (t.form == Type::Result)
                                    {
                                        return Type::result(std::move(elem), self(self, *t.error));
                                    }
                                    if (t.form == Type::Array)
                                    {
                                        return Type::array(std::move(elem), t.length, t.length_text);
                                    }
                                    return Type::compose(t.form, std::move(elem));
                                };
                                resolved = map_assoc(map_assoc, r.result);
                                found_op = true;
                                break;
                            }
                        }
                    });
                if (found_op)
                {
                    return resolved;
                }
            }
        }
        const Caps pc = projection.caps();
        return projection_type(argument, parts->second, projection.borrow_parameter(), projection.copyable(), pc.m_Plain,
                               pc.m_Share, pc.m_Transfer, pc.m_ReloadSafe);
    }
    // c7 slice 3 (D735): a builtin scalar's operator Output is the scalar itself.
    // With bound args naming another type (`f32 impl ops::Mul<V>;`, bound
    // `Mul<V>`) the statement conformance's own Output is looked up below
    // instead.
    for (size_t j = 0; j < parameter.interfaces.size(); ++j)
    {
        const auto* interface = parameter.interfaces[j].second;
        const auto written = j < parameter.interface_args.size() ? parameter.interface_args[j] : std::vector<Type>{};
        if (parts->second == "Output" && BuiltinOperatorConformance(program, argument, interface) &&
            std::ranges::all_of(written,
                                [&](const Type& a)
                                {
                                    return a == argument;
                                }))
        {
            return argument;
        }
    }
    // is1-a2 review: a generic template's list conformance keys its associated
    // types by the template; a template parameter maps to the instance's
    // argument.
    const std::vector<GenericParam>* template_params = nullptr;
    const std::vector<Type>* instance_args = nullptr;
    std::string template_key;
    if (auto s = program.structures->find(argument.name); s != program.structures->end() && s->second->instance_of)
    {
        template_params = &s->second->instance_of->generics;
        instance_args = &s->second->instance_args;
        template_key = s->second->instance_of->type.name.str();
    }
    else if (auto e = program.enumerations->find(argument.name);
             e != program.enumerations->end() && e->second->instance_of)
    {
        template_params = &e->second->instance_of->generics;
        instance_args = &e->second->instance_args;
        template_key = e->second->instance_of->type.name.str();
    }
    for (size_t j = 0; j < parameter.interfaces.size(); ++j)
    {
        const auto* interface = parameter.interfaces[j].second;
        auto found = program.associated_types.end();
        // c7 slice 5 (D737): the conformance with the bound's args first (`T:
        // ops::Mul<f32>` with V's `Mul<f32>` and `Mul<V>` projects
        // `Mul<f32>.Output`).
        if (!interface->generics.empty() && template_key.empty())
        {
            static const std::vector<Type> k_None;
            const auto& written = j < parameter.interface_args.size() ? parameter.interface_args[j] : k_None;
            found = program.associated_types.find(
                {interface, argument.name.str() + '|' + bound_arguments_text(*interface, written, argument)});
        }
        if (found == program.associated_types.end())
        {
            found = program.associated_types.find({interface, argument.name.str()});
        }
        if (found == program.associated_types.end() && !template_key.empty())
        {
            found = program.associated_types.find({interface, template_key});
        }
        if (found == program.associated_types.end())
        {
            continue;
        }
        if (auto type = found->second.find(parts->second); type != found->second.end())
        {
            if (!template_params || !TypeMentionsParameter(type->second))
            {
                return type->second;
            }
            // is1-a7: a template parameter anywhere in the definition (`T`,
            // `Pair<T>`, `T*`, `Pair<T>[2]`) maps to the instance's argument. A
            // projection on a template parameter (`type Holder.Item = T.Item`) cannot
            // be written (parser: E0003 "module-qualified types use '::'"), so none
            // reaches here (is1-a7 review).
            std::function<Type(const Type&)> map = [&](const Type& t) -> Type
            {
                if (t.form == Type::Parameter)
                {
                    // RF2.d.6 (F-045): `type W.T = B.T;` projects the instance's
                    // argument.
                    const auto inner = projection_parts(t);
                    for (size_t i = 0; i < template_params->size() && i < instance_args->size(); ++i)
                    {
                        if (inner && (*template_params)[i].name == inner->first)
                        {
                            return project_associated(program, (*template_params)[i], (*instance_args)[i], t);
                        }
                        if ((*template_params)[i].name == t.name.str())
                        {
                            return (*instance_args)[i];
                        }
                    }
                    return t;
                }
                if (!TypeMentionsParameter(t))
                {
                    return t;
                }
                if (t.form == Type::Named)
                {
                    // Instances are made on one thread (checker / partition), as in
                    // instances.cpp substitute.
                    return substitute_instance_type(program, t, map);
                }
                if (t.signature_leaf())
                { // H9.3d: a fn-type alias target keeps its
                  // params
                    return t.map_signature(map);
                }
                auto element = map(*t.element);
                if (t.form == Type::Result)
                {
                    return Type::result(std::move(element), map(*t.error));
                }
                if (t.form == Type::Array)
                {
                    return rebuild_array_type(std::move(element), t);
                }
                return Type::compose(t.form, std::move(element));
            };
            return map(type->second);
        }
    }
    return projection;
}
// RF2.d.6 (Rhift F-030 reopened): an instance a signature spells
// (`&Core<Null>`) is made before its unit's conformances register, so a field
// `raw: B.Device` keeps the projection `B.Device` (project_associated finds no
// `Null.Device` yet) and reaches lowering unresolved (E9000). Once every
// conformance is known, project such fields through the instance's arguments.
void ReprojectInstanceFields(Program& program)
{
    const DeprecatedSuppressGuard dep_guard(true);
    std::vector<Structure*> instances;
    instances.reserve(program.structure_instances.size());
    for (const auto& [name, structure] : *program.structures)
    {
        if (structure->instance_of)
        {
            instances.push_back(structure);
        }
    }
    std::ranges::sort(instances,
                      [](const Structure* a, const Structure* b)
                      {
                          return a->type.name.str() < b->type.name.str();
                      });
    for (Structure* structure : instances)
    {
        const Structure* generic = structure->instance_of;
        std::function<Type(const Type&)> map = [&](const Type& t) -> Type
        {
            if (const auto parts = projection_parts(t))
            {
                for (size_t i = 0; i < generic->generics.size() && i < structure->instance_args.size(); ++i)
                {
                    const auto& arg = structure->instance_args[i];
                    if (generic->generics[i].name == parts->first && arg.form != Type::Parameter)
                    {
                        return project_associated(program, generic->generics[i], arg, t);
                    }
                }
                return t;
            }
            if (t.form == Type::Named && TypeMentionsParameter(t))
            {
                // A generic instance in the field (`raw: Hold<B.Device>`) was made with
                // the projection as its argument: re-make it over the projected
                // arguments, only when one changes (making an instance counts a body
                // effect, which the LSP probe reads: an untouched instance must not).
                const std::vector<Type>* args = nullptr;
                if (const auto s = program.structures->find(t.name.str()); s != program.structures->end())
                {
                    args = &s->second->instance_args;
                }
                else if (const auto e = program.enumerations->find(t.name.str()); e != program.enumerations->end())
                {
                    args = &e->second->instance_args;
                }
                if (args && std::ranges::any_of(*args,
                                                [&](const Type& a)
                                                {
                                                    return map(a).name != a.name;
                                                }))
                {
                    return substitute_instance_type(program, t, map);
                }
                return t;
            }
            if (t.form == Type::Parameter || t.form == Type::Named || !t.element)
            {
                return t;
            }
            if (t.signature_leaf())
            {
                return t.map_signature(map);
            }
            auto element = map(*t.element);
            if (t.form == Type::Result)
            {
                return Type::result(std::move(element), map(*t.error));
            }
            if (t.form == Type::Array)
            {
                return rebuild_array_type(std::move(element), t);
            }
            return Type::compose(t.form, std::move(element));
        };
        for (auto& field : structure->fields)
        {
            if (TypeMentionsParameter(field.type))
            {
                field.type = map(field.type);
            }
        }
    }
}
// RF2.d.7 (F-049): the first marker of associated type bound `bound` that
// binding `t` misses
// ("Copy" / "Plain" / "Share" / "Transfer"), or null.
const char* AssociatedMarkerMiss(const Program& program, const GenericParam& bound, const Type& t)
{
    if ((bound.copy_bound || bound.plain_bound) && !t.copyable())
    {
        return bound.copy_bound ? "Copy" : "Plain";
    }
    if (bound.plain_bound && !PlainType(program, t))
    {
        return "Plain";
    }
    if (bound.share_bound && !MarkerType(program, t, true))
    {
        return "Share";
    }
    if (bound.transfer_bound && !MarkerType(program, t, false))
    {
        return "Transfer";
    }
    if (bound.no_drop_bound && !SatisfiesNoDrop(t, nullptr))
    {
        return "NoDrop";
    }
    if (bound.owned_bound && !SatisfiesOwned(t, nullptr))
    {
        return "Owned";
    }
    return nullptr;
}
std::string associated_bound_miss(Program& program, const GenericParam& parameter, const Type& argument,
                                  const std::string& name, const Type& projected)
{
    if (TypeMentionsParameter(projected))
    {
        return {};
    }
    for (const auto& [_, owner] : parameter.interfaces)
    {
        if (!owner)
        {
            continue;
        }
        for (const auto& a : owner->types)
        {
            if (a.name != name || !a.bound_resolved || a.bound.empty())
            {
                continue;
            }
            const auto& bound = a.bound.front();
            if (const char* marker = AssociatedMarkerMiss(program, bound, projected))
            {
                return "associated type '" + name + "' of " + owner->name + " for " +
                       display_diagnostic_type(program, argument) + " is `" +
                       display_diagnostic_type(program, projected) + "`, which is not " + marker +
                       " (its bound in the interface)" + BoundFailureTail(program, marker, projected);
            }
            for (size_t j = 0; j < bound.interfaces.size(); ++j)
            {
                const auto* interface = bound.interfaces[j].second;
                static const std::vector<Type> k_None;
                const auto& written = j < bound.interface_args.size() ? bound.interface_args[j] : k_None;
                if (interface && !SatisfiesBound(program, projected, interface, written))
                {
                    return "associated type '" + name + "' of " + owner->name + " for " +
                           display_diagnostic_type(program, argument) + " is `" +
                           display_diagnostic_type(program, projected) + "`, which does not implement " +
                           BoundDisplay(program, interface, written) + " (its bound in the interface)";
                }
            }
        }
    }
    return {};
}

} // namespace Agni
