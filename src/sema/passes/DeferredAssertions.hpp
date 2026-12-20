#pragma once

#include <span>
#include <string>
#include <utility>
#include <vector>

#include "model/BodyChecks.hpp"
#include "sema/body/WorkerOutcome.hpp"
#include "sema/conformance/DefaultMethods.hpp"
#include "sema/passes/DeclarationRecovery.hpp"

namespace Agni
{

class PhaseUnits;
struct Function;
struct Program;
struct Unit;

struct DeferredUnitChecks
{
    Unit* m_Unit = nullptr;
    std::span<const ProgramConstForReq> m_ConstForReqs;
    std::span<const ProgramGenericCallEdge> m_GenericEdges;
    std::span<const ProgramStaticAssertReq> m_StaticAssertReqs;
    std::span<const std::pair<const Function*, std::string>> m_DefaultSelfHits;
    std::span<const ConcreteGenericCall> m_ConcreteCalls;
};

// Full, snapshot, and root-recheck deferred body obligations: collect non-root
// checks, specialize dual-kind default bodies, validate default conformances,
// evaluate deferred `static_assert` and `const for` requirements on concrete
// generic calls, and verify generic `export C fn` instantiations.
void CheckDeferredBodyObligations(Program& program, const PhaseUnits& units,
                                  const std::vector<DefaultConformanceUse>& defaultConformanceUses,
                                  std::span<const DeferredUnitChecks> unitChecks);

// Dirty-body recheck entry point: evaluate deferred `static_assert` and
// `const for` checks for edited concrete calls against `program.non_root_body_checks`.
[[nodiscard]]
auto CheckDirtyDeferredObligations(Program& program,
                                   std::span<const std::span<const ConcreteGenericCall>> concreteCallLists)
    -> SemaBailKind;

} // namespace Agni
