#include "sema/generics/Bindings.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
auto ParameterPosition(const std::vector<GenericParam>& generics, const Type& t) -> std::optional<size_t>
{
    // A projection `T.Name` belongs to T (bound once T is; never bound by
    // itself).
    const auto k_Parts = ProjectionParts(t);
    const std::string k_Name = k_Parts ? k_Parts->first : t.m_Name.Str();
    for (size_t i = 0; i < generics.size(); ++i)
    {
        if (generics[i].m_Name == k_Name)
        {
            return i;
        }
    }
    return std::nullopt;
}
auto SubstituteGenericParams(Program& program, const std::vector<GenericParam>& generics, const Type& t,
                             const Bindings& bound) -> Type
{
    if (HasThreadBail())
    {
        return t;
    }
    if (t.m_Form == Type::Form::Parameter)
    {
        auto index = ParameterPosition(generics, t);
        if (!index || *index >= bound.size() || !bound[*index])
        {
            return t;
        }
        if (!ProjectionParts(t))
        {
            const auto& entry = bound[*index];
            return entry ? *entry : t;
        }
        const auto& entry = bound[*index];
        std::vector<GenericParam> envParams;
        std::vector<Type> envArgs;
        const size_t k_Count = std::min(generics.size(), bound.size());
        if (k_Count > 1)
        {
            envParams.reserve(k_Count - 1);
            envArgs.reserve(k_Count - 1);
            for (size_t i = 0; i < k_Count; ++i)
            {
                if (i == *index)
                {
                    continue;
                }
                if (const auto& sibling = bound[i]; sibling.has_value())
                {
                    envParams.push_back(generics[i]);
                    envArgs.push_back(*sibling);
                }
            }
        }
        auto projected =
            ProjectAssociated(program, generics[*index], entry ? *entry : t, t,
                              envParams.empty() ? nullptr : &envParams, envArgs.empty() ? nullptr : &envArgs);
        if (HasThreadBail())
        {
            return t;
        }
        return projected;
    }
    if (!NeedsSubstitution(t))
    {
        return t;
    }
    if (t.m_Form == Type::Form::Named)
    {
        auto substituted = SubstituteInstanceType(program, t,
                                                  [&](const Type& arg)
                                                  {
                                                      return SubstituteGenericParams(program, generics, arg, bound);
                                                  });
        if (HasThreadBail())
        {
            return t;
        }
        return substituted;
    }
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        std::vector<Type> elements;
        elements.reserve(t.m_Params->size());
        bool changed = false;
        for (const auto& param : *t.m_Params)
        {
            auto mapped = SubstituteGenericParams(program, generics, param, bound);
            if (HasThreadBail())
            {
                return t;
            }
            if (mapped != param)
            {
                changed = true;
            }
            elements.push_back(std::move(mapped));
        }
        return changed ? Type::Tuple(std::move(elements)) : t;
    }
    if (t.SignatureLeaf())
    { // RF2.d.2 (F-035): `fn(&mut Boxed<T>)` / `Fn(T):
      // R`
        auto mapped = t.MapSignature(
            [&](const Type& p)
            {
                return SubstituteGenericParams(program, generics, p, bound);
            });
        if (HasThreadBail())
        {
            return t;
        }
        return mapped;
    }
    if (!t.m_Element)
    {
        return t;
    }
    auto element = SubstituteGenericParams(program, generics, *t.m_Element, bound);
    if (HasThreadBail())
    {
        return t;
    }
    if (t.m_Form == Type::Form::Result)
    {
        auto err = SubstituteGenericParams(program, generics, *t.m_Error, bound);
        if (HasThreadBail())
        {
            return t;
        }
        return Type::Result(std::move(element), std::move(err));
    }
    if (t.m_Form == Type::Form::Array)
    {
        auto arr = SubstituteArrayLength(
            program, std::move(element), t,
            [&](std::string_view paramName) -> const Type*
            {
                for (size_t i = 0; i < generics.size() && i < bound.size(); ++i)
                {
                    if (generics[i].m_Name == paramName && bound[i])
                    {
                        return &*bound[i];
                    }
                }
                return nullptr;
            },
            nullptr, t.m_LengthExpr ? t.m_LengthExpr->m_Span : Span{});
        if (HasThreadBail())
        {
            return t;
        }
        return arr;
    }
    return Type::Compose(t.m_Form, std::move(element));
}

} // namespace
auto GenericParameterIndex(const Function& f, const Type& t) -> std::optional<size_t>
{
    return ParameterPosition(f.m_Generics, t);
}
auto SubstituteGeneric(Program& program, const Function& f, const Type& t, const Bindings& bound) -> Type
{
    return SubstituteGenericParams(program, f.m_Generics, t, bound);
}
auto SubstituteTypeParams(Program& program, const std::vector<GenericParam>& generics, const std::vector<Type>& args,
                          const Type& t) -> Type
{
    Bindings bound(generics.size());
    for (size_t i = 0; i < bound.size() && i < args.size(); ++i)
    {
        bound[i] = args[i];
    }
    return SubstituteGenericParams(program, generics, t, bound);
}

} // namespace Agni
