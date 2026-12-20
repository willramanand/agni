#include "sema/AssociatedTypes.hpp"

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
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/BoundDiagnostics.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/MarkerBounds.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "sema/generics/StructuralBounds.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/Resolve.hpp"

namespace Agni
{

Type projection_type(const Type& parameter, const std::string& name, bool borrows, bool copies, bool plain, bool share,
                     bool transfer, bool reload_safe)
{
    Type projection{parameter.m_Name.Str() + "." + name};
    projection.m_Form = Type::Form::Parameter;
    projection.m_ParameterScope = parameter.m_ParameterScope;
    projection.m_Traits = std::make_shared<TypeTraits>();
    projection.m_Traits->m_Copyable = copies || plain;
    projection.m_Traits->m_Plain = plain;
    projection.m_Traits->m_Share = share;
    projection.m_Traits->m_Transfer = transfer;
    projection.m_Traits->m_ReloadSafe = reload_safe;
    projection.m_Traits->m_ZeroValid = false;
    if (borrows)
    {
        // D124 + D760: one opaque loan set, exclusive (a `&mut` may hide inside)
        // unless Copy.
        projection.m_Traits->m_Borrows = true;
        projection.m_Traits->m_MutableBorrows = !(copies || plain);
    }
    return projection;
}
bool associated_copies(const AssociatedType& a)
{
    return !a.m_Bound.empty() && std::ranges::any_of(a.m_Bound.front().m_Bounds,
                                                   [](const auto& b)
                                                   {
                                                       return b == "Copy" || b == "Plain";
                                                   });
}
std::optional<std::pair<std::string, std::string>> projection_parts(const Type& t)
{
    if (t.m_Form != Type::Form::Parameter)
    {
        return std::nullopt;
    }
    const std::string name = t.m_Name.Str();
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
    if (argument.m_Form == Type::Form::Parameter)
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
                        for (size_t j = 0; j < base.m_Interfaces.size() && !found_op; ++j)
                        {
                            const auto& [owner, interface] = base.m_Interfaces[j];
                            const std::vector<Type>* written =
                                j < base.m_InterfaceArgs.size() ? &base.m_InterfaceArgs[j] : nullptr;
                            for (const auto& r : interface->m_Requirements)
                            {
                                if (r.m_Name != method || !r.m_AsyncFunction)
                                {
                                    continue;
                                }
                                auto map_assoc = [&](const auto& self, const Type& t) -> Type
                                {
                                    if (t.m_Form == Type::Form::Named)
                                    {
                                        if (t.m_Name == "Self")
                                        {
                                            return base.m_Type;
                                        }
                                        if (t.m_Name.StartsWith("Self."))
                                        {
                                            const auto sub = t.m_Name.Str().substr(5);
                                            const auto q =
                                                std::ranges::find_if(base.m_Projections,
                                                                     [&](const GenericParam& qp)
                                                                     {
                                                                         return qp.m_Name == base.m_Name + "." + sub;
                                                                     });
                                            if (q != base.m_Projections.end())
                                            {
                                                return q->m_Type;
                                            }
                                            const bool is_ref = std::ranges::any_of(interface->m_Types,
                                                                                    [&](const auto& a)
                                                                                    {
                                                                                        return a.m_Name == sub && a.m_Ref;
                                                                                    });
                                            const bool is_cp =
                                                std::ranges::any_of(interface->m_Types,
                                                                    [&](const auto& a)
                                                                    {
                                                                        return a.m_Name == sub && associated_copies(a);
                                                                    });
                                            return projection_type(base.m_Type, sub, is_ref, is_cp);
                                        }
                                        for (size_t gi = 0; gi < interface->m_Generics.size(); ++gi)
                                        {
                                            if (t.m_Name == interface->m_Generics[gi].m_Name)
                                            {
                                                if (written && gi < written->size())
                                                {
                                                    return (*written)[gi];
                                                }
                                                if (interface->m_Generics[gi].m_DefaultType)
                                                {
                                                    return self(self, *interface->m_Generics[gi].m_DefaultType);
                                                }
                                            }
                                        }
                                        return owner ? ResolveType(program, *owner, t, base.m_Span) : t;
                                    }
                                    if (!t.m_Element || t.SignatureLeaf())
                                    {
                                        return t;
                                    }
                                    auto elem = self(self, *t.m_Element);
                                    if (t.m_Form == Type::Form::Result)
                                    {
                                        return Type::Result(std::move(elem), self(self, *t.m_Error));
                                    }
                                    if (t.m_Form == Type::Form::Array)
                                    {
                                        return Type::Array(std::move(elem), t.m_Length, t.m_LengthText);
                                    }
                                    return Type::Compose(t.m_Form, std::move(elem));
                                };
                                resolved = map_assoc(map_assoc, r.m_Result);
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
        const Caps pc = projection.Caps();
        return projection_type(argument, parts->second, projection.BorrowParameter(), projection.Copyable(), pc.m_Plain,
                               pc.m_Share, pc.m_Transfer, pc.m_ReloadSafe);
    }
    // c7 slice 3 (D735): a builtin scalar's operator Output is the scalar itself.
    // With bound args naming another type (`f32 impl ops::Mul<V>;`, bound
    // `Mul<V>`) the statement conformance's own Output is looked up below
    // instead.
    for (size_t j = 0; j < parameter.m_Interfaces.size(); ++j)
    {
        const auto* interface = parameter.m_Interfaces[j].second;
        const auto written = j < parameter.m_InterfaceArgs.size() ? parameter.m_InterfaceArgs[j] : std::vector<Type>{};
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
    if (auto s = program.m_Structures->find(argument.m_Name); s != program.m_Structures->end() && s->second->m_InstanceOf)
    {
        template_params = &s->second->m_InstanceOf->m_Generics;
        instance_args = &s->second->m_InstanceArgs;
        template_key = s->second->m_InstanceOf->m_Type.m_Name.Str();
    }
    else if (auto e = program.m_Enumerations->find(argument.m_Name);
             e != program.m_Enumerations->end() && e->second->m_InstanceOf)
    {
        template_params = &e->second->m_InstanceOf->m_Generics;
        instance_args = &e->second->m_InstanceArgs;
        template_key = e->second->m_InstanceOf->m_Type.m_Name.Str();
    }
    for (size_t j = 0; j < parameter.m_Interfaces.size(); ++j)
    {
        const auto* interface = parameter.m_Interfaces[j].second;
        auto found = program.m_AssociatedTypes.end();
        // c7 slice 5 (D737): the conformance with the bound's args first (`T:
        // ops::Mul<f32>` with V's `Mul<f32>` and `Mul<V>` projects
        // `Mul<f32>.Output`).
        if (!interface->m_Generics.empty() && template_key.empty())
        {
            static const std::vector<Type> k_None;
            const auto& written = j < parameter.m_InterfaceArgs.size() ? parameter.m_InterfaceArgs[j] : k_None;
            found = program.m_AssociatedTypes.find(
                {interface, argument.m_Name.Str() + '|' + BoundArgumentsText(*interface, written, argument)});
        }
        if (found == program.m_AssociatedTypes.end())
        {
            found = program.m_AssociatedTypes.find({interface, argument.m_Name.Str()});
        }
        if (found == program.m_AssociatedTypes.end() && !template_key.empty())
        {
            found = program.m_AssociatedTypes.find({interface, template_key});
        }
        if (found == program.m_AssociatedTypes.end())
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
                if (t.m_Form == Type::Form::Parameter)
                {
                    // RF2.d.6 (F-045): `type W.T = B.T;` projects the instance's
                    // argument.
                    const auto inner = projection_parts(t);
                    for (size_t i = 0; i < template_params->size() && i < instance_args->size(); ++i)
                    {
                        if (inner && (*template_params)[i].m_Name == inner->first)
                        {
                            return project_associated(program, (*template_params)[i], (*instance_args)[i], t);
                        }
                        if ((*template_params)[i].m_Name == t.m_Name.Str())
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
                if (t.m_Form == Type::Form::Named)
                {
                    // Instances are made on one thread (checker / partition), as in
                    // instances.cpp substitute.
                    return substitute_instance_type(program, t, map);
                }
                if (t.SignatureLeaf())
                { // H9.3d: a fn-type alias target keeps its
                  // params
                    return t.MapSignature(map);
                }
                auto element = map(*t.m_Element);
                if (t.m_Form == Type::Form::Result)
                {
                    return Type::Result(std::move(element), map(*t.m_Error));
                }
                if (t.m_Form == Type::Form::Array)
                {
                    return rebuild_array_type(std::move(element), t);
                }
                return Type::Compose(t.m_Form, std::move(element));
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
    instances.reserve(program.m_StructureInstances.size());
    for (const auto& [name, structure] : *program.m_Structures)
    {
        if (structure->m_InstanceOf)
        {
            instances.push_back(structure);
        }
    }
    std::ranges::sort(instances,
                      [](const Structure* a, const Structure* b)
                      {
                          return a->m_Type.m_Name.Str() < b->m_Type.m_Name.Str();
                      });
    for (Structure* structure : instances)
    {
        const Structure* generic = structure->m_InstanceOf;
        std::function<Type(const Type&)> map = [&](const Type& t) -> Type
        {
            if (const auto parts = projection_parts(t))
            {
                for (size_t i = 0; i < generic->m_Generics.size() && i < structure->m_InstanceArgs.size(); ++i)
                {
                    const auto& arg = structure->m_InstanceArgs[i];
                    if (generic->m_Generics[i].m_Name == parts->first && arg.m_Form != Type::Form::Parameter)
                    {
                        return project_associated(program, generic->m_Generics[i], arg, t);
                    }
                }
                return t;
            }
            if (t.m_Form == Type::Form::Named && TypeMentionsParameter(t))
            {
                // A generic instance in the field (`raw: Hold<B.Device>`) was made with
                // the projection as its argument: re-make it over the projected
                // arguments, only when one changes (making an instance counts a body
                // effect, which the LSP probe reads: an untouched instance must not).
                const std::vector<Type>* args = nullptr;
                if (const auto s = program.m_Structures->find(t.m_Name.Str()); s != program.m_Structures->end())
                {
                    args = &s->second->m_InstanceArgs;
                }
                else if (const auto e = program.m_Enumerations->find(t.m_Name.Str()); e != program.m_Enumerations->end())
                {
                    args = &e->second->m_InstanceArgs;
                }
                if (args && std::ranges::any_of(*args,
                                                [&](const Type& a)
                                                {
                                                    return map(a).m_Name != a.m_Name;
                                                }))
                {
                    return substitute_instance_type(program, t, map);
                }
                return t;
            }
            if (t.m_Form == Type::Form::Parameter || t.m_Form == Type::Form::Named || !t.m_Element)
            {
                return t;
            }
            if (t.SignatureLeaf())
            {
                return t.MapSignature(map);
            }
            auto element = map(*t.m_Element);
            if (t.m_Form == Type::Form::Result)
            {
                return Type::Result(std::move(element), map(*t.m_Error));
            }
            if (t.m_Form == Type::Form::Array)
            {
                return rebuild_array_type(std::move(element), t);
            }
            return Type::Compose(t.m_Form, std::move(element));
        };
        for (auto& field : structure->m_Fields)
        {
            if (TypeMentionsParameter(field.m_Type))
            {
                field.m_Type = map(field.m_Type);
            }
        }
    }
}
// RF2.d.7 (F-049): the first marker of associated type bound `bound` that
// binding `t` misses
// ("Copy" / "Plain" / "Share" / "Transfer"), or null.
const char* AssociatedMarkerMiss(const Program& program, const GenericParam& bound, const Type& t)
{
    if ((bound.m_CopyBound || bound.m_PlainBound) && !t.Copyable())
    {
        return bound.m_CopyBound ? "Copy" : "Plain";
    }
    if (bound.m_PlainBound && !PlainType(program, t))
    {
        return "Plain";
    }
    if (bound.m_ShareBound && !MarkerType(program, t, true))
    {
        return "Share";
    }
    if (bound.m_TransferBound && !MarkerType(program, t, false))
    {
        return "Transfer";
    }
    if (bound.m_NoDropBound && !SatisfiesNoDrop(t, nullptr))
    {
        return "NoDrop";
    }
    if (bound.m_OwnedBound && !SatisfiesOwned(t, nullptr))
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
    for (const auto& [_, owner] : parameter.m_Interfaces)
    {
        if (!owner)
        {
            continue;
        }
        for (const auto& a : owner->m_Types)
        {
            if (a.m_Name != name || !a.m_BoundResolved || a.m_Bound.empty())
            {
                continue;
            }
            const auto& bound = a.m_Bound.front();
            if (const char* marker = AssociatedMarkerMiss(program, bound, projected))
            {
                return "associated type '" + name + "' of " + owner->m_Name + " for " +
                       DisplayDiagnosticType(program, argument) + " is `" +
                       DisplayDiagnosticType(program, projected) + "`, which is not " + marker +
                       " (its bound in the interface)" + BoundFailureTail(program, marker, projected);
            }
            for (size_t j = 0; j < bound.m_Interfaces.size(); ++j)
            {
                const auto* interface = bound.m_Interfaces[j].second;
                static const std::vector<Type> k_None;
                const auto& written = j < bound.m_InterfaceArgs.size() ? bound.m_InterfaceArgs[j] : k_None;
                if (interface && !SatisfiesBound(program, projected, interface, written))
                {
                    return "associated type '" + name + "' of " + owner->m_Name + " for " +
                           DisplayDiagnosticType(program, argument) + " is `" +
                           DisplayDiagnosticType(program, projected) + "`, which does not implement " +
                           BoundDisplay(program, interface, written) + " (its bound in the interface)";
                }
            }
        }
    }
    return {};
}

} // namespace Agni
