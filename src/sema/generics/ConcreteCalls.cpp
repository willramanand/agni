#include "sema/generics/ConcreteCalls.hpp"

#include <cstddef>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/BodyChecks.hpp"
#include "model/Display.hpp"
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
                                   std::vector<CallStep> worklist{{call.m_Fn, call.m_Args, 0}};
                                   std::set<std::pair<const Function*, std::string>> visited;
                                   for (size_t pos = 0; pos < worklist.size(); ++pos)
                                   {
                                       const auto* fn = worklist[pos].m_Fn;
                                       const auto& currentArgs = worklist[pos].m_Args;
                                       std::string argsKey;
                                       for (const auto& a : currentArgs)
                                       {
                                           argsKey += DisplayType(a) + ',';
                                       }
                                       if (!visited.emplace(fn, argsKey).second)
                                       {
                                           continue;
                                       }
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
                std::vector<std::pair<const Function*, std::vector<Type>>> worklist{{call.m_Fn, call.m_Args}};
                std::set<std::pair<const Function*, std::string>> visited;
                for (size_t pos = 0; pos < worklist.size(); ++pos)
                {
                    const auto [k_Fn, k_CurrentArgs] = worklist[pos];
                    std::string argsKey;
                    for (const auto& a : k_CurrentArgs)
                    {
                        argsKey += DisplayType(a) + ',';
                    }
                    if (!visited.emplace(k_Fn, argsKey).second)
                    {
                        continue;
                    }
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
