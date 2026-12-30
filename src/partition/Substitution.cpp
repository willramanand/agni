#include "sema/Substitution.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "AssociatedProjection.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/DataLayout.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto Instantiator::Substitute(const Type& t) const -> Type
{
    return SubstituteIn(t, m_Generic, m_Arguments, true);
}

void Instantiator::RememberStorage(const Type& type) const
{
    if (!m_HasGenericFrames)
    {
        return;
    }
    const auto* child = &type;
    while (child->m_Form == Type::Form::Array || child->m_Form == Type::Form::Optional)
    {
        child = child->m_Element.get();
    }
    if (child->m_Traits && !child->m_Traits->m_Parametric)
    {
        m_StructuralStorage.try_emplace(type.m_Name.Str(), type, m_RequestUnit, m_RequestSpan);
    }
}

void Instantiator::CheckStorage(const Type& type, size_t unit, Span span) const
{
    if (ComputeStorageLayout(m_Program, type).m_Size > k_StorageLimit)
    {
        Fail(unit, "E0002",
             "implementation limit: a value may occupy at most 1 MiB (" + std::to_string(k_StorageLimit) + " bytes)",
             span);
    }
}

namespace
{
auto ProjectAssociatedWithEnv(Program& program, const GenericParam& owner, const Type& argument, const Type& t,
                              const std::string& path, const std::vector<GenericParam>* envParams,
                              const std::vector<Type>* envArgs, const std::function<void(const std::string&)>& onMiss)
    -> Type
{
    const auto k_Step = [&](const GenericParam& bound, const Type& receiver, const std::string& member)
    {
        if (receiver.m_Form == Type::Form::Parameter)
        {
            return ProjectionType(receiver, member, t.BorrowParameter(), t.Copyable());
        }
        Type projected = member == path ? ProjectAssociated(program, bound, receiver, t, envParams, envArgs)
                                        : ProjectAssociated(program, bound, receiver,
                                                            ProjectionType(owner.m_Type, member), envParams, envArgs);
        // D1014: check template-dependent definitions at each concrete step.
        if (const auto k_Why = AssociatedBoundMiss(program, bound, receiver, member, projected, envParams, envArgs);
            !k_Why.empty())
        {
            onMiss(k_Why);
            return projected;
        }
        return projected;
    };
    if (argument.m_Form != Type::Form::Parameter)
    {
        for (const auto& [k_Name, k_Interface] : owner.m_Interfaces)
        {
            if (!k_Interface)
            {
                continue;
            }
            for (const auto& r : k_Interface->m_Requirements)
            {
                if (!r.m_AsyncFunction)
                {
                    continue;
                }
                const std::string k_OpMember = r.m_Name + ".Op";
                if (path == k_OpMember)
                {
                    return ProjectAssociated(program, owner, argument, t, envParams, envArgs);
                }
                if (path.starts_with(k_OpMember + "."))
                {
                    const Type k_OpType =
                        ProjectAssociated(program, owner, argument,
                                          ProjectionType(owner.m_Type, k_OpMember, t.BorrowParameter(), t.Copyable()),
                                          envParams, envArgs);
                    if (k_OpType.m_Form == Type::Form::Parameter)
                    {
                        return ProjectionType(k_OpType, path.substr(k_OpMember.size() + 1), t.BorrowParameter(),
                                              t.Copyable());
                    }
                    if (const auto* operation = program.LangInterface(LangItem::Operation))
                    {
                        GenericParam opBound;
                        opBound.m_Name = "O";
                        opBound.m_Interfaces.emplace_back(nullptr, operation);
                        return ProjectMembers(opBound, k_OpType, path.substr(k_OpMember.size() + 1), k_Step)
                            .value_or(t);
                    }
                }
            }
        }
    }
    return ProjectMembers(owner, argument, path, k_Step).value_or(t);
}
} // namespace

auto Instantiator::SubstituteProjection(const GenericParam& owner, const Type& argument, const Type& t,
                                        const std::string& path) const -> Type
{
    if (!k_WritableProgram)
    {
        RequestSerialBail("proj");
        return t;
    }
    const auto k_OnMiss = [&](const std::string& why)
    {
        Fail(m_RequestUnit, "E0414", why, m_RequestSpan);
    };
    return ProjectAssociatedWithEnv(*k_WritableProgram, owner, argument, t, path,
                                    m_Generic ? &m_Generic->m_Generics : nullptr, m_Arguments, k_OnMiss);
}

namespace
{
auto AppendSubCacheKey(std::string& key, const Type& cur) -> bool
{
    if (cur.m_LengthExpr || cur.m_Args != nullptr || cur.m_Params != nullptr)
    {
        return false;
    }
    key.push_back(static_cast<char>(cur.m_Form));
    key.push_back(cur.m_SelfSpelled ? '1' : '0');
    const std::string_view k_Name = cur.m_Name.Str();
    key.append(std::to_string(k_Name.size()));
    key.push_back(':');
    key.append(k_Name);
    if (cur.m_Form == Type::Form::Array)
    {
        key.push_back('#');
        key.append(std::to_string(cur.m_Length));
        const std::string_view k_LenText = cur.m_LengthText.Str();
        key.push_back('$');
        key.append(std::to_string(k_LenText.size()));
        key.push_back(':');
        key.append(k_LenText);
    }
    const std::string_view k_Scope = cur.m_ParameterScope.Str();
    key.push_back('@');
    key.append(std::to_string(k_Scope.size()));
    key.push_back(':');
    key.append(k_Scope);
    if (cur.m_Traits)
    {
        const auto& tr = *cur.m_Traits;
        uint32_t bits = 0;
        bits |= tr.m_Copyable ? (1u << 0u) : 0u;
        bits |= tr.m_Cleanup ? (1u << 1u) : 0u;
        bits |= tr.m_Destructor ? (1u << 2u) : 0u;
        bits |= tr.m_Enumeration ? (1u << 3u) : 0u;
        bits |= tr.m_Results ? (1u << 4u) : 0u;
        bits |= tr.m_Parametric ? (1u << 5u) : 0u;
        bits |= tr.m_NeverDrops ? (1u << 6u) : 0u;
        bits |= tr.m_InteriorRoot ? (1u << 7u) : 0u;
        bits |= tr.m_Interior ? (1u << 8u) : 0u;
        bits |= tr.m_Borrows ? (1u << 9u) : 0u;
        bits |= tr.m_MutableBorrows ? (1u << 10u) : 0u;
        bits |= tr.m_LoanDrop ? (1u << 11u) : 0u;
        bits |= tr.m_LinearRoot ? (1u << 12u) : 0u;
        bits |= tr.m_Linear ? (1u << 13u) : 0u;
        bits |= tr.m_ReleasedLinear ? (1u << 14u) : 0u;
        bits |= tr.m_Share ? (1u << 15u) : 0u;
        bits |= tr.m_Transfer ? (1u << 16u) : 0u;
        bits |= tr.m_ReloadSafe ? (1u << 17u) : 0u;
        bits |= tr.m_Plain ? (1u << 18u) : 0u;
        bits |= tr.m_ZeroValid ? (1u << 19u) : 0u;
        bits |= tr.m_Fixed ? (1u << 20u) : 0u;
        key.push_back('T');
        key.append(std::to_string(bits));
        key.push_back(',');
        key.append(std::to_string(static_cast<unsigned>(tr.m_Literal)));
    }
    else
    {
        key.push_back('t');
    }
    if (cur.m_Element)
    {
        key.push_back('[');
        if (!AppendSubCacheKey(key, *cur.m_Element))
        {
            return false;
        }
        key.push_back(']');
    }
    if (cur.m_Error)
    {
        key.push_back('{');
        if (!AppendSubCacheKey(key, *cur.m_Error))
        {
            return false;
        }
        key.push_back('}');
    }
    return true;
}
} // namespace

auto Instantiator::SubstituteIn(const Type& t, const Function* g, const std::vector<Type>* args,
                                bool useMetaScopes) const -> Type
{
    ++m_Substitutions;
    if (t.m_Form != Type::Form::Parameter && !TypeMentionsAnyParameter(t))
    {
        return t;
    }

    std::string cacheKey;
    bool useInstanceCache = false;
    std::string genCacheKey;
    bool useGenCache = false;
    if (g && args && g == m_Generic && args == m_Arguments && (!useMetaScopes || m_MetaScopes.empty()) &&
        !t.m_LengthExpr && t.m_Args == nullptr && t.m_Params == nullptr)
    {
        if (m_SubCacheGeneric != g || m_SubCacheArgs != args)
        {
            m_InstanceSubCache.clear();
            m_SubCacheGeneric = g;
            m_SubCacheArgs = args;
        }
        cacheKey.reserve(t.m_Name.Str().size() + 24);
        if (AppendSubCacheKey(cacheKey, t))
        {
            useInstanceCache = true;
            if (const auto k_Hit = m_InstanceSubCache.find(cacheKey); k_Hit != m_InstanceSubCache.end())
            {
                ++m_SubCacheHits;
                if (m_HasGenericFrames && (k_Hit->second.m_Form == Type::Form::Optional ||
                                           (k_Hit->second.m_Form == Type::Form::Array && !k_Hit->second.m_LengthExpr &&
                                            k_Hit->second.m_Length != Type::k_Unsized)))
                {
                    RememberStorage(k_Hit->second);
                }
                return k_Hit->second;
            }
            if (k_WritableProgram != nullptr && t.m_Form != Type::Form::Parameter && t.m_Traits &&
                t.m_Traits->m_Parametric)
            {
                bool allConcrete = true;
                std::string bindingSig;
                for (size_t i = 0; i < g->m_Generics.size() && i < args->size(); ++i)
                {
                    if (TypeMentionsAnyParameter((*args)[i]))
                    {
                        allConcrete = false;
                        break;
                    }
                    const std::string k_Enc = EncodeMemoType(m_Program, (*args)[i]);
                    if (k_Enc.empty())
                    {
                        allConcrete = false;
                        break;
                    }
                    bindingSig.push_back(';');
                    bindingSig.append(std::to_string(g->m_Generics[i].m_Name.size()));
                    bindingSig.push_back(':');
                    bindingSig.append(g->m_Generics[i].m_Name);
                    bindingSig.push_back('=');
                    bindingSig.append(std::to_string(k_Enc.size()));
                    bindingSig.push_back(':');
                    bindingSig.append(k_Enc);
                }
                if (allConcrete && !bindingSig.empty())
                {
                    genCacheKey = std::to_string(std::bit_cast<std::uintptr_t>(g));
                    genCacheKey.push_back('|');
                    genCacheKey.append(cacheKey);
                    genCacheKey.push_back('|');
                    genCacheKey.append(bindingSig);
                    useGenCache = true;
                    if (const auto k_GenHit = m_GenSubCache.find(genCacheKey); k_GenHit != m_GenSubCache.end())
                    {
                        ++m_SubCacheHits;
                        m_InstanceSubCache.emplace(std::move(cacheKey), k_GenHit->second);
                        return k_GenHit->second;
                    }
                }
            }
        }
    }

    Type computed = [&]() -> Type
    {
        if (t.m_Form == Type::Form::Parameter)
        {
            const auto k_SubProj = [&](const GenericParam& owner, const Type& argument, const std::string& path,
                                       const std::vector<GenericParam>* envParams,
                                       const std::vector<Type>* envArgs) -> Type
            {
                if (!k_WritableProgram)
                {
                    RequestSerialBail("proj");
                    return t;
                }
                const auto k_OnMiss = [&](const std::string& why)
                {
                    Fail(m_RequestUnit, "E0414", why, m_RequestSpan);
                };
                return ProjectAssociatedWithEnv(*k_WritableProgram, owner, argument, t, path, envParams, envArgs,
                                                k_OnMiss);
            };
            // D475: a projection `T.Name` maps through T's argument's impl.
            const auto k_Parts = ProjectionParts(t);
            if (useMetaScopes)
            {
                for (auto it = m_MetaScopes.rbegin(); it != m_MetaScopes.rend(); ++it)
                {
                    if (it->m_Kind == MetaScope::Kind::Variant || it->m_Kind == MetaScope::Kind::Method)
                    {
                        continue;
                    }
                    if (it->m_Kind == MetaScope::Kind::MethodSig)
                    {
                        for (size_t k = 0; k < it->m_TypeBindings.size(); ++k)
                        {
                            if (k_Parts && it->m_TypeBindings[k].first == k_Parts->first)
                            {
                                const size_t k_SigCount = std::min(it->m_BoundParams.size(), it->m_TypeBindings.size());
                                const size_t k_OuterCount =
                                    (g && args) ? std::min(g->m_Generics.size(), args->size()) : 0;
                                std::vector<GenericParam> envParams;
                                std::vector<Type> envArgs;
                                envParams.reserve(k_SigCount + k_OuterCount);
                                envArgs.reserve(k_SigCount + k_OuterCount);
                                for (size_t j = 0; j < k_SigCount; ++j)
                                {
                                    envParams.push_back(it->m_BoundParams[j]);
                                    envArgs.push_back(it->m_TypeBindings[j].second);
                                }
                                for (size_t j = 0; j < k_OuterCount; ++j)
                                {
                                    if (std::ranges::none_of(envParams,
                                                             [&](const GenericParam& p)
                                                             {
                                                                 return p.m_Name == g->m_Generics[j].m_Name;
                                                             }))
                                    {
                                        envParams.push_back(g->m_Generics[j]);
                                        envArgs.push_back((*args)[j]);
                                    }
                                }
                                return k_SubProj(it->m_BoundParams[k], it->m_TypeBindings[k].second, k_Parts->second,
                                                 &envParams, &envArgs);
                            }
                            if (it->m_TypeBindings[k].first == t.m_Name)
                            {
                                return it->m_TypeBindings[k].second;
                            }
                        }
                        continue;
                    }
                    if (k_Parts && it->m_ParamName == k_Parts->first)
                    {
                        return k_SubProj(it->m_BoundParam, it->m_FieldType, k_Parts->second,
                                         g ? &g->m_Generics : nullptr, args);
                    }
                    if (it->m_ParamName == t.m_Name)
                    {
                        return it->m_FieldType;
                    }
                }
            }
            if (g && args)
            {
                for (size_t i = 0; i < g->m_Generics.size() && i < args->size(); ++i)
                {
                    if (k_Parts && g->m_Generics[i].m_Name == k_Parts->first)
                    {
                        return k_SubProj(g->m_Generics[i], (*args)[i], k_Parts->second, &g->m_Generics, args);
                    }
                    if (g->m_Generics[i].m_Name == t.m_Name)
                    {
                        return (*args)[i];
                    }
                }
            }
            return t;
        }
        if (!TypeMentionsAnyParameter(t))
        {
            return t;
        }
        if (t.m_Traits && t.m_Traits->m_Parametric)
        {
            if (!k_WritableProgram)
            {
                const auto k_TryReadOnly = [&]() -> std::optional<Type>
                {
                    const auto k_TryExistingArgs = [&](const std::vector<Type>& instArgs, std::string_view base,
                                                       bool tuple) -> std::optional<Type>
                    {
                        if (tuple && instArgs.size() < 2)
                        {
                            return std::nullopt;
                        }
                        std::string name;
                        if (tuple)
                        {
                            name = "(";
                        }
                        else
                        {
                            name = std::string(base) + "<";
                        }
                        for (size_t i = 0; i < instArgs.size(); ++i)
                        {
                            const Type k_C = SubstituteIn(instArgs[i], g, args, useMetaScopes);
                            if (TypeMentionsAnyParameter(k_C))
                            {
                                return std::nullopt;
                            }
                            if (i > 0)
                            {
                                name += ", ";
                            }
                            name += k_C.m_Name.Str();
                        }
                        name += tuple ? ")" : ">";
                        if (tuple)
                        {
                            if (const Structure* found = FindStructureSv(name); found && found->m_Tuple)
                            {
                                return found->m_Type;
                            }
                            return std::nullopt;
                        }
                        return Type{name};
                    };
                    if (const Structure* st = FindStructure(t.m_Name); st && (st->m_Tuple || st->m_InstanceOf))
                    {
                        const std::string_view k_Base = st->m_InstanceOf
                                                            ? std::string_view(st->m_InstanceOf->m_Type.m_Name.Str())
                                                            : std::string_view{};
                        if (auto probe = k_TryExistingArgs(st->m_InstanceArgs, k_Base, st->m_Tuple))
                        {
                            if (st->m_Tuple)
                            {
                                return probe;
                            }
                            if (const Structure* found = FindStructure(probe->m_Name);
                                found && AtomicInstanceLockFree(m_Program, found->m_Type).empty())
                            {
                                return found->m_Type;
                            }
                        }
                    }
                    else if (const Enumeration* en = FindEnumeration(t.m_Name); en && en->m_InstanceOf)
                    {
                        if (const auto k_Probe =
                                k_TryExistingArgs(en->m_InstanceArgs, en->m_InstanceOf->m_Type.m_Name.Str(), false))
                        {
                            if (const Enumeration* found = FindEnumeration(k_Probe->m_Name))
                            {
                                return found->m_Type;
                            }
                        }
                    }
                    return std::nullopt;
                };
                if (const auto k_Fast = k_TryReadOnly())
                {
                    return *k_Fast;
                }
                RequestSerialBail("param_miss");
                return t;
            }
            // R4c c5 (D473): `Pair<T, u8>` -> the concrete instance (the checker makes
            // it once; partition runs on one thread before lowering reads the type
            // maps).
            Type made = SubstituteInstanceType(MutableProgram(), t,
                                               [&](const Type& arg)
                                               {
                                                   return SubstituteIn(arg, g, args, useMetaScopes);
                                               });
            // H4.2: `Atomic<T>` formed in a generic body, T bound to a non-lock-free
            // type.
            if (const auto k_Why = AtomicInstanceLockFree(m_Program, made); !k_Why.empty())
            {
                Fail(m_RequestUnit, "E0860", k_Why, m_RequestSpan);
                return made;
            }
            return made;
        }
        if (t.SignatureLeaf())
        { // RF2.d.2 (F-035): `fn(&mut Boxed<T>)` / `Fn(T):
          // R`
            return t.MapSignature(
                [&](const Type& p)
                {
                    return SubstituteIn(p, g, args, useMetaScopes);
                });
        }
        auto element = SubstituteIn(*t.m_Element, g, args, useMetaScopes);
        if (t.m_Form == Type::Form::Result)
        {
            Type made = Type::Result(std::move(element), SubstituteIn(*t.m_Error, g, args, useMetaScopes));
            if (!k_WritableProgram)
            {
                if (!TypeMentionsAnyParameter(made))
                {
                    if (const Enumeration* found = FindEnumeration(made.m_Name))
                    {
                        return found->m_Type;
                    }
                    RequestSerialBail("res_miss");
                    return made;
                }
                return made;
            }
            if (!TypeMentionsAnyParameter(made))
            {
                made = InstanceResultShape(MutableProgram(), m_RequestUnit, made);
            }
            return made;
        }
        if (t.m_Form == Type::Form::Array)
        {
            Type made = !t.m_LengthExpr ? Type::Array(std::move(element), t.m_Length, t.m_LengthText) : [&]
            {
                if (!k_WritableProgram)
                {
                    RequestSerialBail("arr");
                    return Type::Array(std::move(element), t.m_Length, t.m_LengthText);
                }
                return SubstituteArrayLength(
                    m_Program, std::move(element), t,
                    [&](std::string_view paramName) -> const Type*
                    {
                        if (g && args)
                        {
                            for (size_t i = 0; i < g->m_Generics.size() && i < args->size(); ++i)
                            {
                                if (g->m_Generics[i].m_Name == paramName)
                                {
                                    return &(*args)[i];
                                }
                            }
                        }
                        return nullptr;
                    },
                    m_Program.m_Units[m_RequestUnit]->m_Source, m_RequestSpan);
            }();
            if (!made.m_LengthExpr && made.m_Length != Type::k_Unsized)
            {
                CheckStorage(made, m_RequestUnit, m_RequestSpan);
                RememberStorage(made);
            }
            return made;
        }
        auto made = Type::Compose(t.m_Form, std::move(element));
        if (made.m_Form == Type::Form::Optional)
        {
            CheckStorage(made, m_RequestUnit, m_RequestSpan);
            RememberStorage(made);
        }
        return made;
    }();

    if (!Bailed())
    {
        if (useGenCache && AtomicInstanceLockFree(m_Program, computed).empty())
        {
            m_GenSubCache.emplace(std::move(genCacheKey), computed);
        }
        if (useInstanceCache)
        {
            m_InstanceSubCache.emplace(std::move(cacheKey), computed);
        }
    }
    return computed;
}

void Instantiator::Fail(size_t unit, const std::string& code, const std::string& message, Span span) const
{
    if (!k_WritableProgram)
    {
        RequestSerialBail();
        return;
    }
    Source& source = *m_Program.m_Units[unit]->m_Source;
    RecordFailure(source, Diagnostic{code, message, span, source.Locate(span)});
    RequestSerialBail("fail");
}

} // namespace Agni
