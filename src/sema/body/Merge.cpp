#include "sema/body/Merge.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/body/Result.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
void SortBodyResults(std::vector<BodyResult>& results)
{
    std::stable_sort(results.begin(), results.end(),
                     [](const BodyResult& a, const BodyResult& b)
                     {
                         return a.m_Key < b.m_Key;
                     });
    for (auto& r : results)
    {
        std::stable_sort(r.m_Diagnostics.begin(), r.m_Diagnostics.end(),
                         [](const Diagnostic& a, const Diagnostic& b)
                         {
                             return a.m_Sequence < b.m_Sequence;
                         });
        std::stable_sort(r.m_Warnings.begin(), r.m_Warnings.end(),
                         [](const Diagnostic& a, const Diagnostic& b)
                         {
                             return a.m_Sequence < b.m_Sequence;
                         });
    }
}

auto CanonicalInstanceRequestId(const DeferredInstanceRequest& req) -> std::string
{
    return std::to_string(static_cast<unsigned>(req.m_Kind)) + ":" + req.m_CanonicalKey;
}
} // namespace

auto MergeBodyResults(Program& program, std::vector<BodyResult>& results,
                      const std::function<void(const BodyResult&, const DeferredInstanceRequest&)>& onUniqueInstance,
                      const std::function<void(const BodyResult&)>& onUnitEffects) -> BodyMergeStats
{
    SortBodyResults(results);

    uint64_t nextDiagSeq = 0;
    uint64_t nextWarnSeq = 0;
    for (const auto& u : program.m_Units)
    {
        if (!u || !u->m_Source)
        {
            continue;
        }
        for (const auto& d : u->m_Source->m_Diagnostics)
        {
            nextDiagSeq = std::max(nextDiagSeq, d.m_Sequence);
        }
        for (const auto& w : u->m_Source->m_Warnings)
        {
            nextWarnSeq = std::max(nextWarnSeq, w.m_Sequence);
        }
    }

    std::unordered_set<std::string> seenInstances;
    BodyMergeStats stats{};

    for (auto& r : results)
    {
        ++stats.m_TasksMerged;
        if (r.m_Stopped)
        {
            ++stats.m_StoppedCount;
        }
        if (r.m_SymbolBudgetExhausted)
        {
            ++stats.m_SymbolOverflowCount;
        }
        stats.m_Telemetry.m_BodiesChecked += r.m_Telemetry.m_BodiesChecked;
        stats.m_Telemetry.m_BorrowRuns += r.m_Telemetry.m_BorrowRuns;
        stats.m_Telemetry.m_BorrowWork += r.m_Telemetry.m_BorrowWork;
        stats.m_Telemetry.m_InstancesRequested += r.m_Telemetry.m_InstancesRequested;
        stats.m_EffectsMerged += r.m_Effects.size();

        Source* unitSource = (r.m_Key.m_UnitIndex < program.m_Units.size() && program.m_Units[r.m_Key.m_UnitIndex])
                                 ? program.m_Units[r.m_Key.m_UnitIndex]->m_Source
                                 : nullptr;
        if (unitSource)
        {
            for (auto& d : r.m_Diagnostics)
            {
                d.m_Sequence = ++nextDiagSeq;
                unitSource->m_Diagnostics.push_back(std::move(d));
                ++stats.m_DiagnosticsMerged;
            }
            for (auto& w : r.m_Warnings)
            {
                w.m_Sequence = ++nextWarnSeq;
                unitSource->m_Warnings.push_back(std::move(w));
                ++stats.m_WarningsMerged;
            }
        }

        if (r.m_Key.m_UnitIndex < program.m_Units.size() && program.m_Units[r.m_Key.m_UnitIndex])
        {
            if (auto& loansOpt = r.m_Loans; loansOpt.has_value())
            {
                auto loans = std::exchange(*loansOpt, BodyLocalLoans{});
                auto& u = *program.m_Units[r.m_Key.m_UnitIndex];
                Function* fn = nullptr;
                if (!r.m_Key.m_IsSynthesized && r.m_Key.m_DeclIndex < u.m_Module.m_Functions.size())
                {
                    fn = &u.m_Module.m_Functions[r.m_Key.m_DeclIndex];
                }
                else if (r.m_Key.m_IsSynthesized && r.m_Key.m_DeclIndex < u.m_Module.m_SynthesizedMethods.size())
                {
                    fn = u.m_Module.m_SynthesizedMethods[r.m_Key.m_DeclIndex].get();
                }
                if (fn)
                {
                    fn->m_ReplacesParameters = std::move(loans.m_ReplacesParameters);
                    fn->m_InferredReceiverView = std::move(loans.m_InferredReceiverView);
                    fn->m_ReplacementCalls = std::move(loans.m_ReplacementCalls);
                }
            }
        }

        for (const auto& req : r.m_InstanceRequests)
        {
            const std::string k_DedupId = CanonicalInstanceRequestId(req);
            if (!seenInstances.insert(k_DedupId).second)
            {
                ++stats.m_DuplicateInstancesDeduped;
                continue;
            }
            ++stats.m_UniqueInstancesCommitted;
            if (onUniqueInstance)
            {
                onUniqueInstance(r, req);
            }
        }

        for (auto& env : r.m_ClosureEnvironments)
        {
            if (env)
            {
                program.m_ClosureEnvironments.push_back(std::move(env));
                ++stats.m_ClosuresCommitted;
            }
        }
        for (auto& poll : r.m_AsyncPolls)
        {
            if (poll)
            {
                program.m_AsyncPolls.push_back(std::move(poll));
                ++stats.m_AsyncPollsCommitted;
            }
        }

        if (!r.m_ConstForReqs.empty() || !r.m_GenericEdges.empty() || !r.m_StaticAssertReqs.empty())
        {
            if (!program.m_NonRootBodyChecks)
            {
                program.m_NonRootBodyChecks = std::make_shared<ProgramBodyChecks>();
            }
            auto& dst = *program.m_NonRootBodyChecks;
            for (auto& req : r.m_ConstForReqs)
            {
                dst.m_ConstForReqs.push_back(std::move(req));
            }
            for (auto& edge : r.m_GenericEdges)
            {
                dst.m_GenericEdges.push_back(std::move(edge));
            }
            for (auto& req : r.m_StaticAssertReqs)
            {
                dst.m_StaticAssertReqs.push_back(std::move(req));
            }
        }

        if (onUnitEffects && (!r.m_Effects.empty() || !r.m_SurfaceDeps.empty()))
        {
            onUnitEffects(r);
        }
    }

    return stats;
}

} // namespace Agni
