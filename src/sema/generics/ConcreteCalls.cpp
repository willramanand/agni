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
        for (const auto& [caller, edges] : callEdges)
        {
            if (reachable.contains(caller))
            {
                continue;
            }
            for (const auto& edge : edges)
            {
                if (reachable.contains(edge.m_Callee))
                {
                    reachable.insert(caller);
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
    for (const auto& [fn, _] : requirements)
    {
        reachable.insert(fn);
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
        if (!m_Reaches.contains(call.fn))
        {
            continue;
        }
        const bool cached_pass = m_Bypass.CachedPass(*call.fn, call.args, m_Edges);
        if (HasThreadBail())
        {
            return;
        }
        if (cached_pass)
        {
            ++m_Program.m_InstanceVerdictCheckerHits;
            continue;
        }
        if (!m_Program.m_VerifiedInstanceVerdicts.empty())
        {
            ++m_Program.m_InstanceVerdictCheckerMisses;
        }
        const auto outcome = RecoverNonThrowing(
            *call.unit->m_Source,
            [&]
            {
                struct CallStep
                {
                    const Function* fn;
                    std::vector<Type> args;
                    size_t parent;
                };
                std::vector<CallStep> worklist{{call.fn, call.args, 0}};
                std::set<std::pair<const Function*, std::string>> visited;
                for (size_t pos = 0; pos < worklist.size(); ++pos)
                {
                    const auto* fn = worklist[pos].fn;
                    const auto& currentArgs = worklist[pos].args;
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
                        bound.push_back(a);
                    }
                    if (const auto k_FoundRequirements = m_Requirements.find(fn);
                        k_FoundRequirements != m_Requirements.end())
                    {
                        for (const auto& req : k_FoundRequirements->second)
                        {
                            const Type target = SubstituteGeneric(m_Program, *fn, req.m_Target, bound);
                            if (HasThreadBail())
                            {
                                return;
                            }
                            if (TypeMentionsParameter(target))
                            {
                                continue;
                            }
                            // Reconstruct the first path to this instance only on a bound miss.
                            const auto context = [&]
                            {
                                std::string prefix = "in call to '" + call.fn->m_Name + "'";
                                if (pos != 0)
                                {
                                    std::vector<const Function*> chain;
                                    for (size_t i = pos; i != 0; i = worklist[i].parent)
                                    {
                                        chain.push_back(worklist[i].fn);
                                    }
                                    prefix += " (instantiation chain: " + call.fn->m_Name;
                                    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
                                    {
                                        prefix += " -> " + (*it)->m_Name;
                                    }
                                    prefix += ')';
                                }
                                return prefix;
                            };
                            CheckConstForTarget(m_Program, req, target, *call.unit->m_Source, call.call_span,
                                                context);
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
        if (outcome.bail != SemaBailKind::None)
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
        if (!m_Reaches.contains(call.fn))
        {
            continue;
        }
        const auto outcome = RecoverNonThrowing(
            *call.unit->m_Source,
            [&]
            {
                std::vector<std::pair<const Function*, std::vector<Type>>> worklist{{call.fn, call.args}};
                std::set<std::pair<const Function*, std::string>> visited;
                for (size_t pos = 0; pos < worklist.size(); ++pos)
                {
                    const auto [fn, currentArgs] = worklist[pos];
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
                        bound.push_back(a);
                    }
                    if (pos > 0 && m_Deferred.contains(fn))
                    {
                        const Type k_SubstitutedResult = SubstituteGeneric(m_Program, *fn, fn->m_Result, bound);
                        if (HasThreadBail())
                        {
                            return;
                        }
                        if (!TypeMentionsParameter(k_SubstitutedResult))
                        {
                            ValidateInstantiatedBorrowResult(m_Program, *call.unit->m_Source, call.call_span, *fn,
                                                             k_SubstitutedResult);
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
                            worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
                        }
                    }
                }
            });
        if (outcome.bail != SemaBailKind::None)
        {
            return;
        }
    }
}

} // namespace Agni
