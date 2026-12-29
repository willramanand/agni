#include "driver/PartitionInputs.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/CguKeys.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/KeyFile.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/SummaryLimits.hpp"
#include "cache/SummaryReach.hpp"
#include "daemon/MetadataCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/OutputPlan.hpp"
#include "driver/PartitionPlan.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/SnapshotPlan.hpp"
#include "driver/SummaryPlan.hpp"
#include "driver/WarmRecheck.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
auto ReachOptions(const FileRequest& fileRequest, const FilePlan& filePlan, const Program& program)
    -> ReachabilityOptions
{
    ReachabilityOptions opts;
    opts.m_Disabled = false;
    opts.m_IsExec = !filePlan.m_Library;
    opts.m_Library = filePlan.m_Library;
    opts.m_TestBuild = fileRequest.m_TestBuild;
    opts.m_BenchBuild = fileRequest.m_BenchBuild;
    opts.m_TestFilter = fileRequest.m_TestFilter;
    opts.m_ExplicitInlineCrossUnit = (fileRequest.m_OptLevel == 1 && filePlan.m_DevSharedDepsActive);
    opts.m_WholeProgram = filePlan.m_Optimize && GetO2Cgus() == O2Cgus::Whole;
    opts.m_DebugLevel = filePlan.m_DebugName;
    if (filePlan.m_Fuzzer)
    {
        opts.m_FuzzTarget = FuzzTargetFunction(program, fileRequest.m_FuzzTarget)->m_LinkName;
    }
    return opts;
}

auto VerifyUnitInputs(PartitionInputs& inputs, const FileRequest& fileRequest, Program& program,
                      const NoopProbe& inputProbe, const WarmRecheck& warm, SummaryPlan& summaryPlan, Timings& timings)
    -> std::expected<void, ReachabilityError>
{
    auto& unitInputs = inputs.m_UnitInputs;
    auto& summaries = summaryPlan.m_Bodies;
    Digest buildSecret;
    if (inputProbe.m_SecretValue)
    {
        buildSecret = *inputProbe.m_SecretValue;
    }
    else
    {
        auto loaded = LoadOrCreateCacheSecret();
        if (!loaded)
        {
            return std::unexpected(ReachabilityError{ReachabilityError::Kind::InternalError, loaded.error()});
        }
        buildSecret = *loaded;
    }
    if (warm.m_Reused && warm.m_Cached && warm.m_Cached->m_Secret == buildSecret &&
        warm.m_Cached->m_UnitInputs.size() == program.m_Units.size())
    {
        // Phase 4A + 7A: clean units and interface-unchanged dirty non-root units
        // keep their invariant interface surface hashes & unit_inputs; recompute
        // ONLY dirty units fresh!
        if (warm.m_Cached->m_InterfaceSurfaceHashes.size() == program.m_Units.size())
        {
            const std::size_t k_UnitCount = program.m_Units.size();
            auto restored = std::make_unique<Program::InterfaceSurfaces>();
            restored->m_Hashes = warm.m_Cached->m_InterfaceSurfaceHashes;
            restored->m_SplitHashes.resize(k_UnitCount);
            restored->m_ReplaceBits.resize(k_UnitCount, 0);
            restored->m_InterfaceFingerprints = warm.m_Cached->m_InterfaceFingerprints;
            if (restored->m_InterfaceFingerprints.size() != k_UnitCount)
            {
                restored->m_InterfaceFingerprints.resize(k_UnitCount);
            }
            if (warm.m_RootDirty)
            {
                restored->m_Hashes[0].clear();
                if (!restored->m_InterfaceFingerprints.empty())
                {
                    restored->m_InterfaceFingerprints[0] = {};
                }
            }
            restored->m_UnitsByModule = warm.m_Cached->m_UnitsByModule;
            program.m_InterfaceSurfaces = std::move(restored);
        }
        unitInputs = warm.m_Cached->m_UnitInputs;
        for (const std::size_t k_U : warm.m_DirtyUnits)
        {
            if (k_U < unitInputs.size())
            {
                unitInputs[k_U] = UnitInputDigest(program, k_U, &timings.m_Counters.m_BytesHashed);
            }
        }
        inputs.m_SummaryReach = warm.m_Cached->m_CachedSummaryReach;
        program.m_BodySummaries = warm.m_Cached->m_CachedBodySummaries.get();
    }
    else if (summaries)
    {
        bool stale = false;
        timings.Measure("summary_verify",
                        [&]
                        {
                            program.m_InterfaceSurfaces.reset();
                            program.m_DeepInterfaceHashes.reset();
                            // P2 b1: on the pool (-j), one task per unit.
                            const std::size_t k_Units = program.m_Units.size();
                            unitInputs = UnitInputDigests(program,
                                                          fileRequest.m_Jobs ? std::min(fileRequest.m_Jobs, k_Units)
                                                                             : DefaultWorkers(k_Units),
                                                          &timings.m_Counters.m_BytesHashed);
                            for (std::size_t u = 0; u < k_Units; ++u)
                            {
                                if (summaries->Skips(u) &&
                                    unitInputs[u] != CacheInternal::DigestBytes(summaries->m_Used[u]->m_Input))
                                {
                                    stale = true;
                                    return;
                                }
                            }
                        });
        if (stale)
        {
            return std::unexpected(ReachabilityError{ReachabilityError::Kind::SummaryStale, {}});
        }
    }
    return {};
}
auto LoadReachability(PartitionInputs& inputs, const FileRequest& fileRequest, const Program& program,
                      SnapshotPlan& snapshots, SummaryPlan& summaryPlan) -> std::expected<void, ReachabilityError>
{
    auto& summaries = summaryPlan.m_Bodies;
    const auto& requestSlot = summaryPlan.k_RequestSlot;
    const auto& summaryReachFile = inputs.m_SummaryReachFile;
    auto& summaryReach = inputs.m_SummaryReach;
    auto& stdReach = inputs.m_StdReach;
    if (summaries && summaries->m_SkippedUnits > 0)
    {
        if (const auto k_LinksOk = TryCheckCacheLinks(fileRequest.m_CacheRoot, requestSlot); !k_LinksOk)
        {
            return std::unexpected(ReachabilityError{ReachabilityError::Kind::InternalError, k_LinksOk.error()});
        }
        std::uint64_t totalSourceBytes = 0;
        for (const auto& u : program.m_Units)
        {
            totalSourceBytes += u->m_Source->m_Text.size();
        }
        if (auto cachedReach = DaemonLookupSummaryReach(summaryReachFile, summaries->m_Secret))
        {
            summaryReach = std::move(*cachedReach);
        }
        else
        {
            summaryReach = ReadSummaryReach(summaries->m_Secret, summaryReachFile, SummarySizeBound(totalSourceBytes));
            if (summaryReach)
            {
                DaemonStoreSummaryReach(summaryReachFile, summaries->m_Secret, *summaryReach);
            }
        }
        if (summaries->m_StdSkippedUnits > 0 && snapshots.m_StdCache && snapshots.m_StdCache->Enabled())
        {
            stdReach = snapshots.m_StdCache->LoadReach(snapshots.m_StdCtxKey);
            if (stdReach)
            {
                if (!summaryReach)
                {
                    summaryReach.emplace();
                }
                std::size_t hydratedReach = 0;
                for (std::size_t u = 0; u < program.m_Units.size(); ++u)
                {
                    if (!summaries->m_UsedStd[u] || u >= summaries->m_Predict.size() ||
                        u >= summaries->m_StdPredict.size())
                    {
                        continue;
                    }
                    const std::string k_LocalKey = CacheInternal::DigestBytes(summaries->m_Predict[u]);
                    const std::string k_StdKey = CacheInternal::DigestBytes(summaries->m_StdPredict[u]);
                    if (!summaryReach->m_Units.contains(k_LocalKey))
                    {
                        if (const auto k_Found = stdReach->m_Units.find(k_StdKey); k_Found != stdReach->m_Units.end())
                        {
                            summaryReach->m_Units.emplace(k_LocalKey, k_Found->second);
                            ++hydratedReach;
                        }
                    }
                }
                if (fileRequest.m_ExplainCache && hydratedReach > 0)
                {
                    const Progress::Hold k_Quiet;
                    std::cerr << "[cache] stdlib cache hydrated " << hydratedReach << " stdlib module summaries\n";
                }
            }
        }
        if (summaryReach)
        {
            for (std::size_t u = 0; u < program.m_Units.size(); ++u)
            {
                if (!summaries->Skips(u) || u >= summaries->m_Predict.size() || !summaries->m_Used[u])
                {
                    continue;
                }
                const std::string k_CurKey = CacheInternal::DigestBytes(summaries->m_Predict[u]);
                if (summaryReach->m_Units.contains(k_CurKey))
                {
                    continue;
                }
                const std::string k_UsedKey = CacheInternal::DigestBytes(summaries->m_Used[u]->m_Predict);
                if (const auto k_Found = summaryReach->m_Units.find(k_UsedKey); k_Found != summaryReach->m_Units.end())
                {
                    summaryReach->m_Units.emplace(k_CurKey, k_Found->second);
                }
            }
        }
    }
    if (summaries && summaryPlan.m_BuildDemandPlan && summaryPlan.m_BuildDemandPlan->m_Stats.m_AdoptedSkips > 0)
    {
        if (!summaryReach)
        {
            summaryReach.emplace();
        }
        for (const auto& dec : summaryPlan.m_BuildDemandPlan->m_Decisions)
        {
            if (!dec.m_ObjectValid || dec.m_BodyRequired || !dec.m_DemandFn ||
                dec.m_UnitIndex >= program.m_Units.size() || dec.m_UnitIndex >= summaries->m_Predict.size() ||
                !program.m_Units[dec.m_UnitIndex])
            {
                continue;
            }
            const auto& fns = program.m_Units[dec.m_UnitIndex]->m_Module.m_Functions;
            if (dec.m_FnIndex >= fns.size() || !fns[dec.m_FnIndex].m_FnSummarySkipped)
            {
                continue;
            }
            const std::string k_UnitKey = CacheInternal::DigestBytes(summaries->m_Predict[dec.m_UnitIndex]);
            const std::string& linkName = fns[dec.m_FnIndex].m_LinkName;
            auto& unitMap = summaryReach->m_Units[k_UnitKey];
            if (!unitMap.contains(linkName))
            {
                unitMap.emplace(linkName, SummaryFunctionReach{linkName, dec.m_DemandFn->m_Callees,
                                                               dec.m_DemandFn->m_NominalTypes});
            }
        }
    }
    return {};
}
} // namespace

auto PartitionInputs::Prepare(const FileRequest& fileRequest, const FilePlan& filePlan, Program& program,
                              const NoopProbe& inputProbe, const WarmRecheck& warm, SnapshotPlan& snapshots,
                              SummaryPlan& summaryPlan, Timings& timings) -> std::expected<Partition, ReachabilityError>
{
    auto& summaries = summaryPlan.m_Bodies;
    std::error_code reachEc;
    const auto k_ReachPath = fileRequest.m_CacheRoot / summaryPlan.k_RequestSlot / "summaries.reach";
    const auto k_AbsReach = Fs::absolute(k_ReachPath, reachEc);
    m_SummaryReachFile = reachEc ? k_ReachPath : k_AbsReach;
    if (auto verified = VerifyUnitInputs(*this, fileRequest, program, inputProbe, warm, summaryPlan, timings);
        !verified)
    {
        return std::unexpected(verified.error());
    }
    if (auto loaded = timings.Measure("load_reachability",
                                      [&]
                                      {
                                          return LoadReachability(*this, fileRequest, program, snapshots, summaryPlan);
                                      });
        !loaded)
    {
        return std::unexpected(loaded.error());
    }
    // D33: one object per CGU, and under --emit-llvm one `ir/<i>.ll` each (D35).
    auto plannedCgus = timings.Measure(
        "partition",
        [&]
        {
            return TryPlanPartition(program, fileRequest.m_OptLevel, ReachOptions(fileRequest, filePlan, program),
                                    m_SummaryReach ? &*m_SummaryReach : nullptr, &timings.m_Counters.m_BorrowWork);
        });
    if (!plannedCgus)
    {
        return std::unexpected(plannedCgus.error());
    }
    auto cgus = std::move(*plannedCgus);
    timings.m_Counters.m_Instances = cgus.m_Instances.size();      // R4c c4 (D117)
    timings.m_Counters.m_InstancesPlaced = cgus.m_InstancesPlaced; // P2 b7
    timings.m_Counters.m_InstanceVerdictHits = cgus.m_InstanceVerdictHits;
    timings.m_Counters.m_InstanceVerdictMisses = cgus.m_InstanceVerdictMisses;
    timings.m_Counters.m_SplitSurfaceCutoffs = summaries ? summaries->m_SplitSurfaceCutoffs : 0;
    timings.m_Counters.m_SplitSurfaceInvalidations = summaries ? summaries->m_SplitSurfaceInvalidations : 0;
    timings.m_Counters.m_SummaryViewEdges = program.m_SummaryViewEdges;

    return cgus;
}
} // namespace Agni
