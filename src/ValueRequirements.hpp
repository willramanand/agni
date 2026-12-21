#pragma once

#include "model/Ast.hpp"
#include "model/BodyChecks.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"
#include "TypedWalk.hpp"

#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{
// A wrapper can store a callback result without exposing it in its signature.
// Infer the restriction once in the defining unit, before an importer hashes
// that unit's public interface. The caller never inspects a provider's body.
class ValueRequirements
{
    std::vector<std::pair<const GenericParam*, GenericParam*>> m_Forwards;

    static auto Slot(Function& fn, const Type& t) -> GenericParam*
    {
        if (t.m_Form == Type::Form::Parameter)
        {
            for (auto& param : fn.m_Generics)
            {
                if (t.m_Name == param.m_Name && t.m_ParameterScope == param.m_Type.m_ParameterScope)
                {
                    return &param;
                }
            }
        }
        return nullptr;
    }

    // The same resolve_type_shape rules apply to written fields and to
    // checked types that will be substituted in a function instance.
    // Only immediate children matter: T*? requires a pointer value but
    // its pointee may still be void.
    template <class Visit, class Require>
    static void InspectParts(const Type& t, Span span, const Visit& visit, const Require& requireValue)
    {
        if (t.m_Element)
        {
            visit(*t.m_Element, span);
            if (t.m_Form == Type::Form::Optional)
            {
                requireValue(*t.m_Element, span, ValueRequirement::Kind::OptionalPayload);
            }
            else if (t.m_Form == Type::Form::Array)
            {
                requireValue(*t.m_Element, span, ValueRequirement::Kind::ArrayElement);
            }
            else if (t.Reference())
            {
                requireValue(*t.m_Element, span, ValueRequirement::Kind::ReferencePayload);
            }
            else if (t.m_Form == Type::Form::Owner)
            {
                requireValue(*t.m_Element, span, ValueRequirement::Kind::OwnerPayload);
            }
        }
        if (t.m_Error)
        {
            visit(*t.m_Error, span);
            requireValue(*t.m_Error, span, ValueRequirement::Kind::ResultError);
        }
        if (t.m_Params)
        {
            const auto k_Kind =
                t.IsTupleType() ? ValueRequirement::Kind::TupleElement : ValueRequirement::Kind::FunctionParameter;
            for (const auto& p : *t.m_Params)
            {
                visit(p, span);
                requireValue(p, span, k_Kind);
            }
        }
    }

    static void RequireSlot(Function& fn, const Type& part, Unit& unit, Span at, ValueRequirement::Kind kind)
    {
        if (auto* p = Slot(fn, part); p && !p->m_RequiresValue)
        {
            p->m_RequiresValue = std::make_shared<ValueRequirement>(&unit, at, kind);
        }
    }

    // Field syntax is resolved again during layout. Only a written type
    // argument here requires a value. An inferred Tag<void> may be phantom.
    template <class Owner>
    static void InspectField(Function& fn, const Owner& owner, const std::vector<Type>& args, const Type& field,
                             Span span)
    {
        const auto k_RequireValue = [&](const Type& part, Span at, ValueRequirement::Kind kind)
        {
            if (part.m_Form != Type::Form::Named || part.m_Args)
            {
                return;
            }
            for (size_t i = 0; i < owner.m_Generics.size() && i < args.size(); ++i)
            {
                if (part.m_Name == owner.m_Generics[i].m_Name)
                {
                    RequireSlot(fn, args[i], *owner.m_GenericUnit, at, kind);
                    return;
                }
            }
        };
        std::vector<const Type*> work{&field};
        const auto k_Visit = [&](const Type& part, Span)
        {
            work.push_back(&part);
        };
        while (!work.empty())
        {
            const auto& t = *work.back();
            work.pop_back();
            InspectParts(t, span, k_Visit, k_RequireValue);
            if (!t.m_Args)
            {
                continue;
            }
            for (const auto& arg : *t.m_Args)
            {
                if (arg.m_Value)
                {
                    continue;
                }
                work.push_back(&arg.m_Type);
                k_RequireValue(arg.m_Type, arg.m_Span, ValueRequirement::Kind::TypeArgument);
            }
        }
    }

public:
    void Record(const Program& program, Unit& unit, Function& fn, std::span<const ProgramGenericCallEdge> edges)
    {
        for (auto& param : fn.m_Generics)
        {
            param.m_RequiresValue.reset();
        }
        std::vector<std::pair<const Type*, Span>> pending;
        std::unordered_set<const Type*> seen;
        const auto k_Visit = [&](const Type& t, Span at)
        {
            if ((t.m_Element || t.m_Params || (t.m_Traits && t.m_Traits->m_Parametric)) && seen.insert(&t).second)
            {
                pending.emplace_back(&t, at.m_Start < at.m_End ? at : fn.m_Span);
            }
        };
        const auto k_RequireValue = [&](const Type& part, Span at, ValueRequirement::Kind kind)
        {
            RequireSlot(fn, part, unit, at, kind);
        };
        k_Visit(fn.m_Result, fn.m_Span);
        for (const auto& p : fn.m_Parameters)
        {
            k_Visit(p.m_Type, p.m_Span);
        }
        // Use the call's span for explicit and inferred arguments. The
        // forwarding graph also covers synthetic calls outside the tree.
        TypedWalk::WalkReachStmtImpl(
            *fn.m_Body,
            [&](const Expr& e)
            {
                if (e.m_InstanceCall)
                {
                    for (const auto& arg : e.m_InstanceCall->m_Args)
                    {
                        k_Visit(arg, e.m_Span);
                    }
                }
            },
            k_Visit);
        for (const auto& edge : edges)
        {
            if (edge.m_Caller != &fn)
            {
                continue;
            }
            for (size_t i = 0; i < edge.m_Args.size(); ++i)
            {
                k_Visit(edge.m_Args[i], fn.m_Span);
                if (auto* param = Slot(fn, edge.m_Args[i]))
                {
                    m_Forwards.emplace_back(&edge.m_Callee->m_Generics[i], param);
                }
            }
        }
        for (size_t idx = 0; idx < pending.size(); ++idx)
        {
            const auto [k_Type, k_At] = pending[idx];
            const Type& t = *k_Type;
            InspectParts(t, k_At, k_Visit, k_RequireValue);
            if (t.m_Form != Type::Form::Named || !t.m_Traits || !t.m_Traits->m_Parametric)
            {
                continue;
            }
            // Even a phantom Tag<Handle<R>> substitutes Handle<R>. Tag<R>
            // itself imposes nothing unless an actual field requires a value.
            if (const auto k_St = program.m_Structures->find(t.m_Name); k_St != program.m_Structures->end())
            {
                const auto& instance = *k_St->second;
                const auto* owner = instance.m_InstanceOf;
                for (const auto& arg : instance.m_InstanceArgs)
                {
                    k_Visit(arg, k_At);
                }
                for (const auto& field : instance.m_Fields)
                {
                    k_Visit(field.m_Type, k_At);
                    if (owner && owner->m_GenericUnit && !owner->m_Closure && !owner->m_AsyncFn)
                    {
                        RequireSlot(fn, field.m_Type, *owner->m_GenericUnit, field.m_Span,
                                    ValueRequirement::Kind::Field);
                    }
                }
                if (owner && owner->m_GenericUnit)
                {
                    for (size_t i = 0; i < owner->m_WrittenFields.size(); ++i)
                    {
                        InspectField(fn, *owner, instance.m_InstanceArgs, owner->m_WrittenFields[i],
                                     owner->m_Fields[i].m_Span);
                    }
                }
            }
            else if (const auto k_En = program.m_Enumerations->find(t.m_Name); k_En != program.m_Enumerations->end())
            {
                const auto& instance = *k_En->second;
                for (const auto& arg : instance.m_InstanceArgs)
                {
                    k_Visit(arg, k_At);
                }
                for (const auto& variant : instance.m_Variants)
                {
                    for (const auto& field : variant.m_Fields)
                    {
                        k_Visit(field.m_Type, k_At);
                    }
                }
                if (const auto* owner = instance.m_InstanceOf; owner && owner->m_GenericUnit)
                {
                    for (size_t v = 0; v < owner->m_WrittenFields.size(); ++v)
                    {
                        const auto& fields = owner->m_WrittenFields[v];
                        for (size_t i = 0; i < fields.size(); ++i)
                        {
                            InspectField(fn, *owner, instance.m_InstanceArgs, fields[i],
                                         owner->m_Variants[v].m_Fields[i].m_Span);
                        }
                    }
                }
            }
        }
    }

    void Publish()
    {
        // Declaration order decides which witness wins when several apply.
        // Each slot transitions once, even across mutually recursive calls.
        std::unordered_map<const GenericParam*, std::vector<GenericParam*>> callers;
        std::vector<const GenericParam*> work;
        for (const auto& [k_Callee, k_Caller] : m_Forwards)
        {
            auto& incoming = callers[k_Callee];
            if (incoming.empty() && k_Callee->m_RequiresValue)
            {
                work.push_back(k_Callee);
            }
            incoming.push_back(k_Caller);
        }
        for (size_t i = 0; i < work.size(); ++i)
        {
            const auto* source = work[i];
            if (const auto k_Found = callers.find(source); k_Found != callers.end())
            {
                for (auto* p : k_Found->second)
                {
                    if (!p->m_RequiresValue)
                    {
                        p->m_RequiresValue = source->m_RequiresValue;
                        work.push_back(p);
                    }
                }
            }
        }
    }
};
} // namespace Agni
