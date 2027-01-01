#include "sema/generics/ConcreteCalls.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/LengthPrefix.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodyChecks.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/BorrowedResults.hpp"
#include "sema/body/WorkerOutcome.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/ConstForTarget.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/VerdictBypass.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
constexpr size_t k_MaxConcreteCallExpansions = 4096;
constexpr size_t k_MaxConcreteCallTypeDepth = 256;
constexpr size_t k_MaxConcreteTypeKeyBytes = size_t{64} * 1024;

void AppendKeyUnsigned(std::string& out, uint64_t value)
{
    char digits[24];
    const auto [k_End, k_Ec] = std::to_chars(digits, digits + sizeof(digits), value);
    if (k_Ec == std::errc{})
    {
        AppendLengthPrefixed(out, std::string_view(digits, static_cast<size_t>(k_End - digits)));
    }
}

// Scoped canonical identity for concrete-call visited sets: preserves module
// qualification, parameter scope, ABI/variadic flags, array lengths and
// nested type arguments (never DisplayType, which strips module prefixes).
auto AppendScopedTypeKey(const Type& t, std::string& out, size_t depth) -> bool
{
    if (depth > k_MaxConcreteCallTypeDepth || out.size() > k_MaxConcreteTypeKeyBytes)
    {
        return false;
    }
    AppendKeyUnsigned(out, static_cast<uint64_t>(t.m_Form));
    out.push_back(t.m_ShareQualified ? 'S' : 's');
    AppendLengthPrefixed(out, t.m_ParameterScope.Str());
    AppendLengthPrefixed(out, t.m_Name.Str());
    if (t.m_Form == Type::Form::Array || t.Simd())
    {
        if (t.m_LengthExpr)
        {
            out.push_back('E');
            AppendLengthPrefixed(out, t.m_LengthText.Str());
        }
        else
        {
            out.push_back('L');
            AppendKeyUnsigned(out, t.m_Length);
        }
    }
    if (t.m_Form == Type::Form::FnPointer)
    {
        out.push_back(t.CFnPointer() ? '1' : '0');
        out.push_back(t.CVariadic() ? '1' : '0');
        AppendKeyUnsigned(out, static_cast<uint64_t>(t.FnAbi()));
    }
    if (t.m_Params)
    {
        out.push_back('P');
        AppendKeyUnsigned(out, t.m_Params->size());
        for (const auto& p : *t.m_Params)
        {
            if (!AppendScopedTypeKey(p, out, depth + 1))
            {
                return false;
            }
        }
    }
    else
    {
        out.push_back('p');
    }
    if (t.m_Args)
    {
        out.push_back('G');
        AppendKeyUnsigned(out, t.m_Args->size());
        for (const auto& a : *t.m_Args)
        {
            out.push_back(a.m_Value ? 'V' : 'T');
            if (!AppendScopedTypeKey(a.m_Type, out, depth + 1))
            {
                return false;
            }
        }
    }
    else
    {
        out.push_back('g');
    }
    if (t.m_Element)
    {
        out.push_back('M');
        if (!AppendScopedTypeKey(*t.m_Element, out, depth + 1))
        {
            return false;
        }
    }
    else
    {
        out.push_back('m');
    }
    if (t.m_Error)
    {
        out.push_back('R');
        if (!AppendScopedTypeKey(*t.m_Error, out, depth + 1))
        {
            return false;
        }
    }
    else
    {
        out.push_back('r');
    }
    return out.size() <= k_MaxConcreteTypeKeyBytes;
}

auto EncodeScopedArgsKey(std::span<const Type> args, std::string& out) -> bool
{
    out.clear();
    AppendKeyUnsigned(out, args.size());
    for (const auto& a : args)
    {
        if (!AppendScopedTypeKey(a, out, 0))
        {
            return false;
        }
    }
    return true;
}

void RecordExpansionLimit(const ConcreteGenericCall& call, bool typeDepth)
{
    if (typeDepth)
    {
        RecordThreadStop(*call.m_Unit->m_Source, "E0002",
                         "generic call check for '" + call.m_Fn->m_Name + "' exceeded the type nesting limit of " +
                             std::to_string(k_MaxConcreteCallTypeDepth) +
                             " levels; a generic fn that calls itself with ever larger arguments never ends",
                         call.m_CallSpan);
        return;
    }
    RecordThreadStop(*call.m_Unit->m_Source, "E0002",
                     "generic call check for '" + call.m_Fn->m_Name + "' exceeded the expansion limit of " +
                         std::to_string(k_MaxConcreteCallExpansions) +
                         " instantiations; a generic fn that calls itself with ever larger arguments never ends",
                     call.m_CallSpan);
}

void IncludeCallers(std::unordered_set<const Function*>& reachable, const GenericCallEdges& callEdges)
{
    for (bool grew = true; grew;)
    {
        grew = false;
        // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
        for (const auto& [k_Caller, k_Edges] : callEdges)
        {
            if (reachable.contains(k_Caller))
            {
                continue;
            }
            for (const auto& edge : k_Edges)
            {
                if (reachable.contains(edge.m_Callee))
                {
                    reachable.insert(k_Caller);
                    grew = true;
                    break;
                }
            }
        }
    }
}
auto ConstForCallers(const ConstForRequirements& requirements, const GenericCallEdges& edges)
    -> std::unordered_set<const Function*>
{
    std::unordered_set<const Function*> reachable;
    // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
    for (const auto& [k_Fn, k_Unused] : requirements)
    {
        reachable.insert(k_Fn);
    }

    IncludeCallers(reachable, edges);
    return reachable;
}
} // namespace
ConstForChecks::ConstForChecks(Program& program, const ConstForRequirements& requirements,
                               const GenericCallEdges& edges)
    : m_Program(program), m_Requirements(requirements), m_Edges(edges), m_Reaches(ConstForCallers(requirements, edges)),
      m_Bypass(program)
{
}
void ConstForChecks::Check(std::span<const ConcreteGenericCall> calls) const
{
    for (const auto& call : calls)
    {
        if (!m_Reaches.contains(call.m_Fn))
        {
            continue;
        }
        const bool k_CachedPass = m_Bypass.CachedPass(*call.m_Fn, call.m_Args, m_Edges);
        if (HasThreadBail())
        {
            return;
        }
        if (k_CachedPass)
        {
            ++m_Program.m_InstanceVerdictCheckerHits;
            continue;
        }
        if (!m_Program.m_VerifiedInstanceVerdicts.empty())
        {
            ++m_Program.m_InstanceVerdictCheckerMisses;
        }
        const auto k_Outcome =
            RecoverNonThrowing(*call.m_Unit->m_Source,
                               [&]
                               {
                                   struct CallStep
                                   {
                                       const Function* m_Fn;
                                       std::vector<Type> m_Args;
                                       size_t m_Parent;
                                   };
                                   std::vector<CallStep> worklist;
                                   std::set<std::pair<const Function*, std::string>> visited;
                                   std::string rootKey;
                                   if (!EncodeScopedArgsKey(call.m_Args, rootKey))
                                   {
                                       RecordExpansionLimit(call, true);
                                       return;
                                   }
                                   visited.emplace(call.m_Fn, std::move(rootKey));
                                   worklist.push_back({call.m_Fn, call.m_Args, 0});
                                   for (size_t pos = 0; pos < worklist.size(); ++pos)
                                   {
                                       const auto* fn = worklist[pos].m_Fn;
                                       const auto& currentArgs = worklist[pos].m_Args;
                                       std::vector<std::optional<Type>> bound;
                                       bound.reserve(currentArgs.size());
                                       for (const auto& a : currentArgs)
                                       {
                                           bound.emplace_back(a);
                                       }
                                       if (const auto k_FoundRequirements = m_Requirements.find(fn);
                                           k_FoundRequirements != m_Requirements.end())
                                       {
                                           for (const auto& req : k_FoundRequirements->second)
                                           {
                                               const Type k_Target =
                                                   SubstituteGeneric(m_Program, *fn, req.m_Target, bound);
                                               if (HasThreadBail())
                                               {
                                                   return;
                                               }
                                               if (TypeMentionsParameter(k_Target))
                                               {
                                                   continue;
                                               }
                                               // Reconstruct the first path to this instance only on a bound miss.
                                               const auto k_Context = [&]
                                               {
                                                   std::string prefix = "in call to '" + call.m_Fn->m_Name + "'";
                                                   if (pos != 0)
                                                   {
                                                       std::vector<const Function*> chain;
                                                       for (size_t i = pos; i != 0; i = worklist[i].m_Parent)
                                                       {
                                                           chain.push_back(worklist[i].m_Fn);
                                                       }
                                                       prefix += " (instantiation chain: " + call.m_Fn->m_Name;
                                                       for (auto it = chain.rbegin(); it != chain.rend(); ++it)
                                                       {
                                                           prefix += " -> " + (*it)->m_Name;
                                                       }
                                                       prefix += ')';
                                                   }
                                                   return prefix;
                                               };
                                               CheckConstForTarget(m_Program, req, k_Target, *call.m_Unit->m_Source,
                                                                   call.m_CallSpan, k_Context);
                                               if (HasThreadBail())
                                               {
                                                   return;
                                               }
                                           }
                                       }
                                       if (const auto k_FoundEdges = m_Edges.find(fn); k_FoundEdges != m_Edges.end())
                                       {
                                           for (const auto& edge : k_FoundEdges->second)
                                           {
                                               if (!m_Reaches.contains(edge.m_Callee))
                                               {
                                                   continue;
                                               }
                                               std::vector<Type> nextArgs;
                                               nextArgs.reserve(edge.m_Args.size());
                                               for (const auto& a : edge.m_Args)
                                               {
                                                   nextArgs.push_back(SubstituteGeneric(m_Program, *fn, a, bound));
                                                   if (HasThreadBail())
                                                   {
                                                       return;
                                                   }
                                               }
                                               std::string nextKey;
                                               if (!EncodeScopedArgsKey(nextArgs, nextKey))
                                               {
                                                   RecordExpansionLimit(call, true);
                                                   return;
                                               }
                                               if (visited.contains({edge.m_Callee, nextKey}))
                                               {
                                                   continue;
                                               }
                                               if (visited.size() >= k_MaxConcreteCallExpansions)
                                               {
                                                   RecordExpansionLimit(call, false);
                                                   return;
                                               }
                                               visited.emplace(edge.m_Callee, std::move(nextKey));
                                               worklist.push_back({edge.m_Callee, std::move(nextArgs), pos});
                                           }
                                       }
                                   }
                               });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            return;
        }
    }
}
DeferredReferenceChecks::DeferredReferenceChecks(Program& program, const GenericCallEdges& edges)
    : m_Program(program), m_Edges(edges)
{
    for (const auto& unit : program.m_Units)
    {
        if (!unit)
        {
            continue;
        }
        for (const auto& f : unit->m_Module.m_Functions)
        {
            if (IsDeferredParamRefResult(f))
            {
                m_Deferred.insert(&f);
            }
        }
        for (const auto& fp : unit->m_Module.m_SynthesizedMethods)
        {
            if (fp && IsDeferredParamRefResult(*fp))
            {
                m_Deferred.insert(fp.get());
            }
        }
    }

    if (!m_Deferred.empty())
    {
        m_Reaches = m_Deferred;
        IncludeCallers(m_Reaches, m_Edges);
    }
}
void DeferredReferenceChecks::Check(std::span<const ConcreteGenericCall> calls) const
{
    for (const auto& call : calls)
    {
        if (!m_Reaches.contains(call.m_Fn))
        {
            continue;
        }
        const auto k_Outcome = RecoverNonThrowing(
            *call.m_Unit->m_Source,
            [&]
            {
                std::vector<std::pair<const Function*, std::vector<Type>>> worklist;
                std::set<std::pair<const Function*, std::string>> visited;
                std::string rootKey;
                if (!EncodeScopedArgsKey(call.m_Args, rootKey))
                {
                    RecordExpansionLimit(call, true);
                    return;
                }
                visited.emplace(call.m_Fn, std::move(rootKey));
                worklist.emplace_back(call.m_Fn, call.m_Args);
                for (size_t pos = 0; pos < worklist.size(); ++pos)
                {
                    const auto [k_Fn, k_CurrentArgs] = worklist[pos];
                    std::vector<std::optional<Type>> bound;
                    bound.reserve(k_CurrentArgs.size());
                    for (const auto& a : k_CurrentArgs)
                    {
                        bound.emplace_back(a);
                    }
                    if (pos > 0 && m_Deferred.contains(k_Fn))
                    {
                        const Type k_SubstitutedResult = SubstituteGeneric(m_Program, *k_Fn, k_Fn->m_Result, bound);
                        if (HasThreadBail())
                        {
                            return;
                        }
                        if (!TypeMentionsParameter(k_SubstitutedResult))
                        {
                            ValidateInstantiatedBorrowResult(m_Program, *call.m_Unit->m_Source, call.m_CallSpan, *k_Fn,
                                                             k_SubstitutedResult);
                            if (HasThreadBail())
                            {
                                return;
                            }
                        }
                    }
                    if (const auto k_FoundEdges = m_Edges.find(k_Fn); k_FoundEdges != m_Edges.end())
                    {
                        for (const auto& edge : k_FoundEdges->second)
                        {
                            if (!m_Reaches.contains(edge.m_Callee))
                            {
                                continue;
                            }
                            std::vector<Type> nextArgs;
                            nextArgs.reserve(edge.m_Args.size());
                            for (const auto& a : edge.m_Args)
                            {
                                nextArgs.push_back(SubstituteGeneric(m_Program, *k_Fn, a, bound));
                                if (HasThreadBail())
                                {
                                    return;
                                }
                            }
                            std::string nextKey;
                            if (!EncodeScopedArgsKey(nextArgs, nextKey))
                            {
                                RecordExpansionLimit(call, true);
                                return;
                            }
                            if (visited.contains({edge.m_Callee, nextKey}))
                            {
                                continue;
                            }
                            if (visited.size() >= k_MaxConcreteCallExpansions)
                            {
                                RecordExpansionLimit(call, false);
                                return;
                            }
                            visited.emplace(edge.m_Callee, std::move(nextKey));
                            worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
                        }
                    }
                }
            });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            return;
        }
    }
}

} // namespace Agni
