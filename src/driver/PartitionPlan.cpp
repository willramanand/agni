#include "driver/PartitionPlan.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <ratio>
#include <string>
#include <system_error>
#include <utility>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/KeyFile.hpp"
#include "cache/PartitionMemo.hpp"
#include "driver/InstanceVerdict.hpp"
#include "driver/PartitionStrategy.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/BodySharing.hpp"
#include "partition/CodegenUnits.hpp"
#include "partition/CrossUnitCost.hpp"
#include "partition/InstanceCounters.hpp"
#include "partition/InstanceMemo.hpp"
#include "partition/InstancePlan.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Memo.hpp"
#include "partition/Partition.hpp"
#include "partition/QueryIndex.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"
#include "WorkCounts.hpp"

namespace Agni
{
namespace
{
void PopulatePartitionAnalysis(Partition& result)
{
    const auto k_Mode = ParseQueryIndexMode();
    const auto k_DetailEnv = TryEnvironmentValue("AGNI_INTERNAL_TIMINGS_DETAIL");
    const bool k_DetailActive = k_DetailEnv && *k_DetailEnv && **k_DetailEnv == "1";
    const auto k_OptReportEnv = TryEnvironmentValue("AGNI_INTERNAL_OPT_REPORT");
    const bool k_OptReportActive = k_OptReportEnv && *k_OptReportEnv && !(*k_OptReportEnv)->empty();
    const bool k_CollectStats = k_DetailActive || k_OptReportActive || k_Mode == QueryIndexMode::Verify;
    result.m_QueryIndex = PartitionQueryIndex::Build(result, k_Mode, k_CollectStats);
    if (ParseCostModelMode() == CostModelMode::Shadow || k_OptReportActive)
    {
        result.m_CostShadow = BuildCrossUnitCostShadow(result);
    }
}
} // namespace

auto PlanPartition(Program& program, int optLevel) -> Partition
{
    return PlanPartition(program, optLevel, ReachabilityOptions{});
}

auto PlanPartition(Program& program, int optLevel, const ReachabilityOptions& reachOpts,
                   const SummaryReachMap* summaryReach, uint64_t* borrowWork) -> Partition
{
    auto planned = TryPlanPartition(program, optLevel, reachOpts, summaryReach, borrowWork);
    if (!planned)
    {
        const char* msg = planned.error().m_Kind == ReachabilityError::Kind::SummaryStale
                              ? "stale module summary"
                              : planned.error().m_Message.c_str();
        std::fprintf(stderr, "internal error: %s\n", msg);
        std::fflush(stderr);
        std::abort();
    }
    return std::move(*planned);
}

auto TryPlanPartition(Program& program, int optLevel, const ReachabilityOptions& reachOpts,
                      const SummaryReachMap* summaryReach, uint64_t* borrowWork)
    -> std::expected<Partition, ReachabilityError>
{
    namespace Fs = std::filesystem;
    const auto k_Counters =
        g_ActiveWork ? InstanceCounters{&g_ActiveWork->m_User, &g_ActiveWork->m_Standard} : InstanceCounters{};
    const bool k_Optimize = optLevel > 0;
    const bool k_WholeProgram = k_Optimize && GetO2Cgus() == O2Cgus::Whole;
    const bool k_ExplicitInlineOnly =
        optLevel == 1 && reachOpts.m_ExplicitInlineCrossUnit && GetO2Cgus() == O2Cgus::Module;
    const bool k_CrossUnit = (optLevel >= 2 && GetO2Cgus() == O2Cgus::Module) || k_ExplicitInlineOnly;
    const auto k_Strategy = k_WholeProgram ? PartitionStrategy::WholeProgram
                            : k_CrossUnit  ? PartitionStrategy::CrossUnit
                                           : PartitionStrategy::PerUnit;
    Partition result;
    const auto k_Placement = k_WholeProgram ? InstancePlacement::Copies : GetInstancePlacement();
    InitializePartition(program, result, k_Strategy, k_Placement);
    result.m_CrossUnitBudget.m_ExplicitInlineOnly = k_ExplicitInlineOnly;

    const auto k_HasUnitError = [&]
    {
        return !program.m_Units.empty() && program.m_Units[0]->m_Source &&
               !program.m_Units[0]->m_Source->m_Diagnostics.empty();
    };
    const bool k_Pruning = ReachabilityEnabled(reachOpts);
    const bool k_UseMemo = !k_WholeProgram && k_Pruning && PartitionMemoEnabled() &&
                           (!program.m_BodySummaries || program.m_BodySummaries->m_Read) && !InstanceRecheckForced() &&
                           !program.m_Units.empty();
    const auto k_TraceMemoEnv = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PARTITION_MEMO");
    const bool k_TraceMemo = k_TraceMemoEnv && *k_TraceMemoEnv == "1";
    std::optional<Fs::path> memoDir;
    std::optional<Digest> memoSecret;
    if (k_UseMemo)
    {
        memoDir = PartitionMemoDirectory();
        if (memoDir)
        {
            const auto k_T0 = std::chrono::steady_clock::now();
            if (program.m_BodySummaries)
            {
                memoSecret = program.m_BodySummaries->m_Secret;
            }
            else
            {
                auto loaded = LoadOrCreateCacheSecret();
                if (loaded)
                {
                    memoSecret = *loaded;
                }
                else if (k_TraceMemo)
                {
                    std::cerr << "[partition-memo] invalid_or_tampered\n";
                }
            }
            if (memoSecret)
            {
                const Digest k_SlotKey = ComputePartitionSlotKey(*memoSecret, program, optLevel, reachOpts);
                const Fs::path k_MemoFile = *memoDir / (ToHex(k_SlotKey) + ".pmem");
                const auto k_Candidate =
                    ReadPartitionMemo(*memoSecret, k_MemoFile, PartitionMemoSizeBound(program.m_Units.size()));
                const auto k_T1 = std::chrono::steady_clock::now();
                if (!k_Candidate)
                {
                    if (k_TraceMemo)
                    {
                        std::error_code ec;
                        const bool k_Existed = Fs::exists(k_MemoFile, ec) && !ec;
                        std::cerr << (k_Existed ? "[partition-memo] invalid_or_tampered\n" : "[partition-memo] miss\n");
                    }
                }
                else
                {
                    const auto k_KeyInfo =
                        ComputePartitionMemoKey(*memoSecret, program, optLevel, reachOpts, summaryReach, &*k_Candidate);
                    if (!k_KeyInfo)
                    {
                        if (k_TraceMemo)
                        {
                            std::cerr << "[partition-memo] invalid_or_tampered\n";
                        }
                        DiscardPartitionReplay(program, result, k_Strategy, k_Placement);
                        result.m_CrossUnitBudget.m_ExplicitInlineOnly = k_ExplicitInlineOnly;
                    }
                    else
                    {
                        const auto k_T2 = std::chrono::steady_clock::now();
                        if (DigestEqual(k_Candidate->m_ProgramDigest, k_KeyInfo->m_ProgramDigest) &&
                            MaterializePartitionMemo(program, *k_Candidate, result, k_Counters))
                        {
                            const auto k_T3 = std::chrono::steady_clock::now();
                            PopulateMemoryNames(program, result);
                            PopulatePartitionAnalysis(result);
                            const auto k_T4 = std::chrono::steady_clock::now();
                            if (k_TraceMemo)
                            {
                                const auto k_Ms = [](auto a, auto b)
                                {
                                    return std::chrono::duration<double, std::milli>(b - a).count();
                                };
                                std::cerr << "[partition-memo] hit " << k_MemoFile.string()
                                          << " read=" << k_Ms(k_T0, k_T1) << "ms key=" << k_Ms(k_T1, k_T2)
                                          << "ms mat=" << k_Ms(k_T2, k_T3) << "ms mem=" << k_Ms(k_T3, k_T4) << "ms\n";
                            }
                            return result;
                        }
                        if (k_HasUnitError())
                        {
                            return result;
                        }
                        if (k_TraceMemo)
                        {
                            size_t mismatchU = SIZE_MAX;
                            for (size_t u = 0; u < program.m_Units.size() && u < k_Candidate->m_UnitPlacements.size() &&
                                               u < k_KeyInfo->m_UnitPlacements.size();
                                 ++u)
                            {
                                if (!DigestEqual(k_Candidate->m_UnitPlacements[u], k_KeyInfo->m_UnitPlacements[u]))
                                {
                                    mismatchU = u;
                                    break;
                                }
                            }
                            if (mismatchU < program.m_Units.size())
                            {
                                std::cerr << "[partition-memo] miss unit=" << mismatchU << " ("
                                          << program.m_Units[mismatchU]->m_Module.m_Name << ")\n";
                            }
                            else
                            {
                                std::cerr << "[partition-memo] miss\n";
                            }
                        }
                        DiscardPartitionReplay(program, result, k_Strategy, k_Placement);
                        result.m_CrossUnitBudget.m_ExplicitInlineOnly = k_ExplicitInlineOnly;
                    }
                }
            }
        }
    }

    MarkConformanceExports(program, result);

    result.m_ReachabilityPruned = k_Pruning;
    ReachabilityReplay replay;
    if (const auto* summaries = program.m_BodySummaries)
    {
        replay = {summaryReach, summaries->m_Predict, &summaries->m_ReplayedFnInstanceCalls,
                  summaries->m_ReplayedInstanceCalls};
    }
    std::optional<ReachablePlan> plan;
    const Reachability* reach = nullptr;
    if (k_Pruning)
    {
        auto planned = PlanReachableInstances(program, result, reachOpts, replay, k_Counters);
        if (!planned)
        {
            return std::unexpected(planned.error());
        }
        if (k_HasUnitError())
        {
            return result;
        }
        plan.emplace(std::move(*planned));
        reach = &plan->m_Reach;
    }
    BuildCodegenUnits(program, result, k_Strategy, reach);
    if (plan)
    {
        FinalizeReachableInstances(program, result, *plan, replay, CheckInstanceVerdicts, borrowWork);
    }
    else
    {
        PlaceInstances(program, result, k_Counters, CheckInstanceVerdicts);
    }
    if (k_HasUnitError())
    {
        return result;
    }
    if (k_CrossUnit)
    {
        IndexPlacedInstances(result);
    }
    PopulateMemoryNames(program, result);
    PopulatePartitionAnalysis(result);
    if (ResolveGenericBodySharingMode() != GenericBodySharingMode::Off && plan && plan->m_Instantiator)
    {
        const auto k_Sharing = AnalyzePartitionBodySharing(program, result, plan->m_Instantiator->m_Templates,
                                                           plan->m_Instantiator->m_ArgsOf, reachOpts.m_DebugLevel);
        result.m_SpecStats.m_BodySharingEligible = k_Sharing.m_InstancesEligible;
        result.m_SpecStats.m_BodySharingShared = k_Sharing.m_InstancesShareable;
    }
    if (k_UseMemo && memoDir && memoSecret && plan)
    {
        auto keyInfo = ComputePartitionMemoKey(*memoSecret, program, optLevel, reachOpts, summaryReach, nullptr);
        if (!keyInfo)
        {
            if (k_TraceMemo)
            {
                std::cerr << "[partition-memo] write failed: memo key error\n";
            }
        }
        else
        {
            PartitionMemo outMemo;
            outMemo.m_SlotKey = keyInfo->m_SlotKey;
            outMemo.m_ProgramDigest = keyInfo->m_ProgramDigest;
            outMemo.m_UnitInputs = std::move(keyInfo->m_UnitInputs);
            outMemo.m_UnitPlacements = std::move(keyInfo->m_UnitPlacements);
            if (CapturePartitionMemo(program, result, *plan, outMemo) &&
                WritePartitionMemo(*memoSecret, *memoDir, outMemo) && k_TraceMemo)
            {
                std::cerr << "[partition-memo] written " << (*memoDir / (ToHex(outMemo.m_SlotKey) + ".pmem")).string()
                          << "\n";
            }
        }
    }
    if (plan && plan->m_Instantiator)
    {
        plan->m_Instantiator->FlushSpecStats();
    }
    return result;
}

} // namespace Agni
