#pragma once

#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "model/BodyChecks.hpp"
#include "sema/generics/VerdictBypass.hpp"

namespace Agni
{

struct ConcreteGenericCall;
struct Function;
struct Program;
using ConstForRequirements = std::unordered_map<const Function*, std::vector<ProgramConstForReq>>;

// The two passes borrow one immutable call graph and check the original
// per-unit call spans. Their indexes are released between passes.
class ConstForChecks
{
public:
    ConstForChecks(Program& program, const ConstForRequirements& requirements, const GenericCallEdges& edges);
    void Check(std::span<const ConcreteGenericCall> calls) const;

private:
    Program& m_Program;
    const ConstForRequirements& m_Requirements;
    const GenericCallEdges& m_Edges;
    std::unordered_set<const Function*> m_Reaches;
    VerdictBypassContext m_Bypass;
};
class DeferredReferenceChecks
{
public:
    DeferredReferenceChecks(Program& program, const GenericCallEdges& edges);
    [[nodiscard]]
    auto HasWork() const noexcept -> bool
    {
        return !m_Deferred.empty();
    }
    void Check(std::span<const ConcreteGenericCall> calls) const;

private:
    Program& m_Program;
    const GenericCallEdges& m_Edges;
    std::unordered_set<const Function*> m_Deferred;
    std::unordered_set<const Function*> m_Reaches;
};

// Visit each unit in the caller's existing order. Full and dirty body checks
// share both passes without copying results or retaining a Checker.
template <typename VisitUnits>
void CheckConcreteCalls(Program& program, const ConstForRequirements& requirements, const GenericCallEdges& edges,
                        VisitUnits&& visit)
{
    if (!requirements.empty())
    {
        const ConstForChecks k_ConstFor(program, requirements, edges);
        visit(k_ConstFor);
    }
    if (!edges.empty())
    {
        const DeferredReferenceChecks k_References(program, edges);
        if (k_References.HasWork())
        {
            visit(k_References);
        }
    }
}

} // namespace Agni
