#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/BodyChecks.hpp"
#include "model/BodyEffects.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/body/TaskPlan.hpp"

namespace Agni
{

struct BodyLocalLoans
{
    std::vector<bool> m_ReplacesParameters;
    ReceiverView m_InferredReceiverView;
    std::vector<ReplacementCall> m_ReplacementCalls;
    uint64_t m_BorrowWork = 0;
};

struct BodyTelemetry
{
    size_t m_BodiesChecked = 0;
    size_t m_BorrowRuns = 0;
    uint64_t m_BorrowWork = 0;
    size_t m_InstancesRequested = 0;
};

// Worker-local accumulator for one function / synthesized method body check.
struct BodyResult
{
    BodyTaskKey m_Key{};
    int32_t m_NextLocalSymbol = 0;
    bool m_SymbolBudgetExhausted = false;
    bool m_Stopped = false;

    std::vector<Diagnostic> m_Diagnostics;
    std::vector<Diagnostic> m_Warnings;
    std::optional<BodyLocalLoans> m_Loans;

    std::vector<DeferredInstanceRequest> m_InstanceRequests;
    std::vector<std::unique_ptr<Structure>> m_ClosureEnvironments;
    std::vector<std::unique_ptr<Function>> m_AsyncPolls;
    std::vector<ProgramConstForReq> m_ConstForReqs;
    std::vector<ProgramGenericCallEdge> m_GenericEdges;
    std::vector<ProgramStaticAssertReq> m_StaticAssertReqs;

    std::vector<RecordedEffect> m_Effects;
    std::vector<SurfaceDependency> m_SurfaceDeps;
    BodyTelemetry m_Telemetry{};

    void ResetFor(const BodyTaskKey& taskKey)
    {
        m_Key = taskKey;
        m_NextLocalSymbol = taskKey.m_BaseSymbol;
        m_SymbolBudgetExhausted = false;
        m_Stopped = false;
        m_Diagnostics.clear();
        m_Warnings.clear();
        m_Loans.reset();
        m_InstanceRequests.clear();
        m_ClosureEnvironments.clear();
        m_AsyncPolls.clear();
        m_ConstForReqs.clear();
        m_GenericEdges.clear();
        m_StaticAssertReqs.clear();
        m_Effects.clear();
        m_SurfaceDeps.clear();
        m_Telemetry = {};
    }

    auto AllocSymbol() noexcept -> int32_t
    {
        if (m_Key.m_BaseSymbol < 0 || m_Key.m_SymbolStride <= 0 || m_NextLocalSymbol < 0)
        {
            m_SymbolBudgetExhausted = true;
            return -1;
        }
        const int64_t k_Limit =
            std::min<int64_t>(static_cast<int64_t>(INT32_MAX),
                              static_cast<int64_t>(m_Key.m_BaseSymbol) + static_cast<int64_t>(m_Key.m_SymbolStride));
        if (static_cast<int64_t>(m_NextLocalSymbol) >= k_Limit)
        {
            m_SymbolBudgetExhausted = true;
            return -1;
        }
        return m_NextLocalSymbol++;
    }

    void RecordDiagnostic(Diagnostic diagnostic)
    {
        diagnostic.m_Sequence = m_Diagnostics.size() + 1;
        m_Diagnostics.push_back(std::move(diagnostic));
    }

    void RecordWarning(Diagnostic warning)
    {
        warning.m_Sequence = m_Warnings.size() + 1;
        m_Warnings.push_back(std::move(warning));
    }

    void RecordInstance(DeferredInstanceRequest req)
    {
        ++m_Telemetry.m_InstancesRequested;
        m_InstanceRequests.push_back(std::move(req));
    }

    void RecordEffect(RecordedEffect effect)
    {
        m_Effects.push_back(std::move(effect));
    }
};

} // namespace Agni
