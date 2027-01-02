#include "Noop.hpp"

#include "base/concurrency/AdmissionBudget.hpp"
#include "base/concurrency/SchedulerTrace.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "config.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonBudget.hpp"
#include "daemon/DaemonCache.hpp"
#include "NativeTools.hpp"
#include "platform/Environment.hpp"
#include "platform/FileLock.hpp"
#include "platform/Files.hpp"
#include "platform/O1Pipeline.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "base/Digest.hpp"
#include "cache/InputManifest.hpp"
#include "cache/Manifest.hpp"
#include "cache/Products.hpp"
#include "cache/StatIndex.hpp"
#include "base/Hash.hpp"
#include "platform/FileStat.hpp"
#include "support/Fingerprint.hpp"
#include "cache/KeyFile.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <expected>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>

#include <psapi.h>
#else
#include <cstdio>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace Fs = std::filesystem;

namespace Agni
{
void Counters::CountIr(const std::string& ir)
{
    bool body = false;
    for (size_t at = 0; at < ir.size();)
    {
        auto end = ir.find('\n', at);
        if (end == std::string::npos)
        {
            end = ir.size();
        }
        const std::string_view k_Line(ir.data() + at, end - at);
        if (k_Line.starts_with("define "))
        {
            ++m_FunctionsLowered;
            body = true;
        }
        else if (k_Line == "}")
        {
            body = false;
        }
        else if (body && k_Line.starts_with("  ") && !k_Line.starts_with("  ;"))
        {
            ++m_IrInstructions;
        }
        at = end + 1;
    }
}

auto Counters::ExplainObjects() const -> std::string
{
    return "[cache] object_bytes_reused=" + std::to_string(m_ObjectBytesReused) +
           " object_digest_hits=" + std::to_string(m_ObjectDigestHits) +
           " object_bytes_streamed=" + std::to_string(m_ObjectBytesStreamed) + '\n';
}

auto SampleProcessMemory() -> ProcessMemorySample
{
    ProcessMemorySample sample;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    if (::GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof(pmc)))
    {
        sample.m_PeakRssBytes = static_cast<uint64_t>(pmc.PeakWorkingSetSize);
        sample.m_WorkingSetBytes = static_cast<uint64_t>(pmc.WorkingSetSize);
    }
#else
#ifdef __linux__
    if (std::ifstream statm("/proc/self/statm"); statm)
    {
        unsigned long long sizePages = 0;
        unsigned long long residentPages = 0;
        if (statm >> sizePages >> residentPages)
        {
            const long k_PageSize = ::sysconf(_SC_PAGESIZE);
            if (k_PageSize > 0)
            {
                sample.m_WorkingSetBytes = static_cast<uint64_t>(residentPages) * static_cast<uint64_t>(k_PageSize);
            }
        }
    }
#endif
    struct rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0)
    {
#ifdef __APPLE__
        sample.m_PeakRssBytes = static_cast<uint64_t>(ru.ru_maxrss);
#else
        sample.m_PeakRssBytes = static_cast<uint64_t>(ru.ru_maxrss) * 1024ULL;
#endif
    }
    if (sample.m_WorkingSetBytes == 0)
    {
        sample.m_WorkingSetBytes = sample.m_PeakRssBytes;
    }
#endif
    if (sample.m_PeakRssBytes < sample.m_WorkingSetBytes)
    {
        sample.m_PeakRssBytes = sample.m_WorkingSetBytes;
    }
    return sample;
}

auto Timings::Json(bool llvmLoaded) const -> std::string
{
    std::ostringstream out;
    const double k_Total =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_Origin).count();
    double timed = 0;
    out << "{\"schema_version\":\"0.2\",\"cache_hit\":" << (m_Hit ? "true" : "false")
        << ",\"llvm_loaded\":" << (llvmLoaded ? "true" : "false") << ",\"milliseconds\":{";
    size_t i = 0;
    std::string nested;
    for (const auto& [k_Name, k_Ms] : m_Stages)
    {
        out << (i++ ? "," : "") << Agni::Support::JsonString(k_Name) << ':' << k_Ms;
        if (NestedStage(k_Name))
        {
            // Listed so readers sum the top-level stages without copying nested_stage().
            nested += (nested.empty() ? "" : ",") + Agni::Support::JsonString(k_Name);
        }
        else
        {
            timed += k_Ms;
        }
    }
    const auto& c = m_Counters;
    out << "},\"nested_stages\":[" << nested << "],\"total_ms\":" << k_Total
        << ",\"untimed_ms\":" << std::max(0.0, k_Total - timed)
        << ",\"counters\":{\"functions_lowered\":" << c.m_FunctionsLowered
        << ",\"ir_instructions\":" << c.m_IrInstructions << ",\"cgus_built\":" << c.m_CgusBuilt
        << ",\"cgus_reused\":" << c.m_CgusReused << ",\"processes_spawned\":" << c.m_ProcessesSpawned
        << ",\"bytes_hashed\":" << c.m_BytesHashed << ",\"borrow_work\":" << c.m_BorrowWork
        << ",\"instances\":" << c.m_Instances << ",\"modules_checked\":" << c.m_ModulesChecked
        << ",\"object_bytes_reused\":" << c.m_ObjectBytesReused << ",\"object_digest_hits\":" << c.m_ObjectDigestHits
        << ",\"object_bytes_streamed\":" << c.m_ObjectBytesStreamed << ",\"link_input_bytes\":" << c.m_LinkInputBytes
        << ",\"units_summarized\":" << c.m_UnitsSummarized << ",\"units_tainted\":" << c.m_UnitsTainted
        << ",\"fns_tainted\":" << c.m_FnsTainted << ",\"bodies_unparsed\":" << c.m_BodiesUnparsed
        << ",\"instances_placed\":" << c.m_InstancesPlaced << ",\"fast_cgus\":" << c.m_FastCgus
        << ",\"llvm_cgus\":" << c.m_LlvmCgus << ",\"std_snapshot_hit\":" << c.m_StdSnapshotHit
        << ",\"daemon_program_hit\":" << c.m_DaemonProgramHit
        << ",\"instance_verdict_hits\":" << c.m_InstanceVerdictHits
        << ",\"instance_verdict_misses\":" << c.m_InstanceVerdictMisses
        << ",\"split_surface_cutoffs\":" << c.m_SplitSurfaceCutoffs
        << ",\"split_surface_invalidations\":" << c.m_SplitSurfaceInvalidations
        << ",\"summary_view_edges\":" << c.m_SummaryViewEdges << ",\"parallel_body_tasks\":" << c.m_ParallelBodyTasks
        << ",\"parallel_body_workers\":" << c.m_ParallelBodyWorkers
        << ",\"parallel_body_fallbacks\":" << c.m_ParallelBodyFallbacks
        << ",\"pkg_snapshot_hits\":" << c.m_PkgSnapshotHits << ",\"pkg_snapshot_misses\":" << c.m_PkgSnapshotMisses
        << ",\"pkg_snapshot_hydrated_modules\":" << c.m_PkgSnapshotHydratedModules;
    const auto k_WriteWork = [&](std::string_view name, uint64_t OriginWork::* field)
    {
        const auto k_User = c.m_Work.m_User.*field;
        const auto k_Standard = c.m_Work.m_Standard.*field;
        out << ",\"" << name << "\":" << k_User + k_Standard << ",\"user_" << name << "\":" << k_User << ",\"std_"
            << name << "\":" << k_Standard;
    };
    k_WriteWork("bodies_checked", &OriginWork::m_BodiesChecked);
    k_WriteWork("borrow_runs", &OriginWork::m_BorrowRuns);
    k_WriteWork("instances_requested", &OriginWork::m_InstancesRequested);
    k_WriteWork("instances_created", &OriginWork::m_InstancesCreated);
    k_WriteWork("partition_keys_recomputed", &OriginWork::m_PartitionKeysRecomputed);
    const auto k_Mem = SampleProcessMemory();
    out << "},\"summary\":" << (m_SummaryJson.empty() ? "{}" : m_SummaryJson)
        << ",\"memory\":{\"peak_rss_bytes\":" << k_Mem.m_PeakRssBytes
        << ",\"working_set_bytes\":" << k_Mem.m_WorkingSetBytes << "}}\n";
    return out.str();
}

namespace
{
struct TimingsRetryCarry
{
    StageMap m_AttemptedStages;
    std::map<std::string, std::map<std::string, uint64_t, std::less<>>, std::less<>> m_Reasons;
    std::map<std::string, uint64_t, std::less<>> m_Retries;
    uint64_t m_RetryCount = 0;
};

auto RetryCarry() -> std::optional<TimingsRetryCarry>&
{
    thread_local std::optional<TimingsRetryCarry> sRetryCarry;
    return sRetryCarry;
}

void IncrementBoundedCategory(std::map<std::string, uint64_t, std::less<>>& counts, std::string_view category)
{
    const std::string_view k_Key = category.empty() ? std::string_view("other") : category;
    if (const auto k_Existing = counts.find(k_Key); k_Existing != counts.end())
    {
        ++k_Existing->second;
        return;
    }
    if (k_Key == "other")
    {
        if (counts.size() < Timings::k_MaxReasonCategories)
        {
            counts.emplace("other", uint64_t{1});
        }
        return;
    }
    const size_t k_Reserved = counts.contains("other") ? 0 : 1;
    if (counts.size() + k_Reserved < Timings::k_MaxReasonCategories)
    {
        counts.emplace(std::string(k_Key), uint64_t{1});
        return;
    }
    ++counts["other"];
}

void WriteStageMapJson(std::ostringstream& out, const StageMap& stages)
{
    out << '{';
    size_t idx = 0;
    for (const auto& [k_Name, k_Ms] : stages)
    {
        out << (idx++ ? "," : "") << Agni::Support::JsonString(k_Name) << ':' << k_Ms;
    }
    out << '}';
}

void WriteCountMapJson(std::ostringstream& out, const std::map<std::string, uint64_t, std::less<>>& counts)
{
    out << '{';
    size_t idx = 0;
    for (const auto& [k_Name, k_Count] : counts)
    {
        out << (idx++ ? "," : "") << Agni::Support::JsonString(k_Name) << ':' << k_Count;
    }
    out << '}';
}
} // namespace

void Timings::RecordReason(std::string_view bucket, std::string_view category)
{
    if (bucket.empty())
    {
        return;
    }
    auto it = m_Reasons.find(bucket);
    if (it == m_Reasons.end())
    {
        const auto [k_Inserted, k_Ok] =
            m_Reasons.emplace(std::string(bucket), std::map<std::string, uint64_t, std::less<>>{});
        (void)k_Ok;
        it = k_Inserted;
    }
    IncrementBoundedCategory(it->second, category);
}

void Timings::BeginAttempt()
{
    m_AttemptBaseline = m_Stages;
}

void Timings::RecordRetry(std::string_view reason)
{
    ++m_RetryCount;
    IncrementBoundedCategory(m_Retries, reason);
    for (const auto& [k_Name, k_Ms] : m_Stages)
    {
        double base = 0.0;
        if (const auto k_Bit = m_AttemptBaseline.find(k_Name); k_Bit != m_AttemptBaseline.end())
        {
            base = k_Bit->second;
        }
        const double k_Delta = std::max(0.0, k_Ms - base);
        if (k_Delta > 0.0)
        {
            m_AttemptedStages[k_Name] += k_Delta;
            m_AttemptedStagesLocal[k_Name] += k_Delta;
        }
    }
    m_AttemptBaseline = m_Stages;
}

void Timings::RecordSessionRetry(std::string_view reason)
{
    m_AttemptBaseline = m_AttemptedStagesLocal;
    RecordRetry(reason);
}

void Timings::SaveRetryState() const
{
    RetryCarry().emplace(TimingsRetryCarry{m_AttemptedStages, m_Reasons, m_Retries, m_RetryCount});
}

void Timings::RestoreRetryState()
{
    auto& carry = RetryCarry();
    if (!carry)
    {
        RecordRetry("summary_stale");
        return;
    }
    m_AttemptedStages = std::move(carry->m_AttemptedStages);
    m_Reasons = std::move(carry->m_Reasons);
    m_Retries = std::move(carry->m_Retries);
    m_RetryCount = carry->m_RetryCount;
    carry.reset();
    m_AttemptedStagesLocal.clear();
    m_AttemptBaseline.clear();
}

void Timings::ClearRetryState()
{
    RetryCarry().reset();
}

auto Timings::DetailJson(bool llvmLoaded) const -> std::string
{
    const double k_Total =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_Origin).count();
    StageMap topLevel;
    StageMap nested;
    double timed = 0.0;
    for (const auto& [k_Name, k_Ms] : m_Stages)
    {
        if (NestedStage(k_Name))
        {
            nested.emplace(k_Name, k_Ms);
        }
        else
        {
            topLevel.emplace(k_Name, k_Ms);
            timed += k_Ms;
        }
    }
    StageMap exclusive = topLevel;
    for (const auto& [k_Name, k_Ms] : nested)
    {
        const auto k_Dot = k_Name.find('.');
        if (k_Dot == std::string::npos || k_Name.find('.', k_Dot + 1) != std::string::npos)
        {
            continue;
        }
        const std::string k_Parent = k_Name.substr(0, k_Dot);
        if (const auto k_Pit = exclusive.find(k_Parent); k_Pit != exclusive.end())
        {
            k_Pit->second = std::max(0.0, k_Pit->second - k_Ms);
        }
    }
    StageMap adopted;
    for (const auto& [k_Name, k_Ms] : m_Stages)
    {
        double attemptedLocal = 0.0;
        if (const auto k_Ait = m_AttemptedStagesLocal.find(k_Name); k_Ait != m_AttemptedStagesLocal.end())
        {
            attemptedLocal = k_Ait->second;
        }
        const double k_Adopted = std::max(0.0, k_Ms - attemptedLocal);
        if (k_Adopted > 0.0 || attemptedLocal == 0.0)
        {
            adopted.emplace(k_Name, k_Adopted);
        }
    }
    struct CriticalEntry
    {
        std::string m_Stage;
        double m_Ms = 0.0;
        double m_ExclusiveMs = 0.0;
    };
    std::vector<CriticalEntry> critical;
    critical.reserve(topLevel.size());
    for (const auto& [k_Name, k_Ms] : topLevel)
    {
        const double k_Excl = exclusive[k_Name];
        critical.push_back(CriticalEntry{k_Name, k_Ms, k_Excl});
    }
    std::sort(critical.begin(), critical.end(),
              [](const CriticalEntry& left, const CriticalEntry& right)
              {
                  if (left.m_Ms != right.m_Ms)
                  {
                      return left.m_Ms > right.m_Ms;
                  }
                  return left.m_Stage < right.m_Stage;
              });

    std::ostringstream out;
    out << "{\"schema_version\":\"0.2-detail\",\"cache_hit\":" << (m_Hit ? "true" : "false")
        << ",\"llvm_loaded\":" << (llvmLoaded ? "true" : "false") << ",\"total_ms\":" << k_Total
        << ",\"untimed_ms\":" << std::max(0.0, k_Total - timed) << ",\"top_level_stages_ms\":";
    WriteStageMapJson(out, topLevel);
    out << ",\"nested_stages_ms\":";
    WriteStageMapJson(out, nested);
    out << ",\"exclusive_stages_ms\":";
    WriteStageMapJson(out, exclusive);
    out << ",\"attempted_stages_ms\":";
    WriteStageMapJson(out, m_AttemptedStages);
    out << ",\"adopted_stages_ms\":";
    WriteStageMapJson(out, adopted);
    out << ",\"critical_path_stages\":[";
    for (size_t idx = 0; idx < critical.size(); ++idx)
    {
        out << (idx ? "," : "") << "{\"stage\":" << Agni::Support::JsonString(critical[idx].m_Stage)
            << ",\"ms\":" << critical[idx].m_Ms << ",\"exclusive_ms\":" << critical[idx].m_ExclusiveMs << '}';
    }
    out << "],\"retry_count\":" << m_RetryCount << ",\"retries\":";
    WriteCountMapJson(out, m_Retries);
    out << ",\"reason_histograms\":{";
    static constexpr std::array<std::string_view, 5> k_StandardBuckets = {
        "noop_outcome", "check_eligibility", "snapshot_outcome", "summary_outcome", "warm_outcome"};
    size_t bucketIdx = 0;
    for (const std::string_view k_Bucket : k_StandardBuckets)
    {
        out << (bucketIdx++ ? "," : "") << Agni::Support::JsonString(k_Bucket) << ':';
        if (const auto k_It = m_Reasons.find(k_Bucket); k_It != m_Reasons.end())
        {
            WriteCountMapJson(out, k_It->second);
        }
        else
        {
            out << "{}";
        }
    }
    for (const auto& [k_Bucket, k_Counts] : m_Reasons)
    {
        const bool k_IsStandard = std::find(k_StandardBuckets.begin(), k_StandardBuckets.end(),
                                            std::string_view(k_Bucket)) != k_StandardBuckets.end();
        if (k_IsStandard)
        {
            continue;
        }
        out << (bucketIdx++ ? "," : "") << Agni::Support::JsonString(k_Bucket) << ':';
        WriteCountMapJson(out, k_Counts);
    }
    const auto k_Mem = SampleProcessMemory();
    out << "},\"check_cache\":{\"probe_attempts\":" << m_CheckProbeAttempts << ",\"exact_hits\":" << m_CheckExactHits
        << ",\"input_bytes_read\":" << m_CheckInputBytesRead
        << ",\"diagnostics_replayed\":" << m_CheckDiagnosticsReplayed << ",\"validation_us\":" << m_CheckValidationUs
        << "},\"fn_reuse\":{\"mode\":" << Agni::Support::JsonString(m_FnReuseMode)
        << ",\"eligible\":" << m_FnReuseEligible << ",\"predicted_hits\":" << m_FnReusePredictedHits
        << ",\"adopted_hits\":" << m_FnReuseAdoptedHits << ",\"body_changed\":" << m_FnReuseBodyChanged
        << ",\"dep_invalidated\":" << m_FnReuseDepInvalidated << ",\"scc_invalidated\":" << m_FnReuseSccInvalidated
        << ",\"excluded\":" << m_FnReuseExcluded << ",\"materialized\":" << m_FnReuseMaterialized << '}'
        << ",\"build_fn_reuse\":{\"mode\":" << Agni::Support::JsonString(m_BuildFnReuseMode)
        << ",\"predicted_skips\":" << m_BuildFnReusePredictedSkips
        << ",\"adopted_skips\":" << m_BuildFnReuseAdoptedSkips
        << ",\"object_valid_units\":" << m_BuildFnReuseObjectValidUnits
        << ",\"object_valid_cgus\":" << m_BuildFnReuseObjectValidCgus << ",\"dirty_units\":" << m_BuildFnReuseDirtyUnits
        << ",\"missing_object_units\":" << m_BuildFnReuseMissingObjectUnits
        << ",\"observe_actual_hits\":" << m_BuildFnReuseObserveActualHits
        << ",\"observe_overpredicted\":" << m_BuildFnReuseObserveOverpredicted
        << ",\"observe_underpredicted\":" << m_BuildFnReuseObserveUnderpredicted << '}';
    out << ",\"generics\":{\"requests\":" << m_Generics.m_Requests
        << ",\"unique_identities\":" << m_Generics.m_UniqueIdentities
        << ",\"same_request_dedup_hits\":" << m_Generics.m_SameRequestDedupHits
        << ",\"substitutions\":" << m_Generics.m_Substitutions
        << ",\"substitution_cache_hits\":" << m_Generics.m_SubstitutionCacheHits
        << ",\"bodies_cloned\":" << m_Generics.m_BodiesCloned
        << ",\"concrete_borrow_checks\":" << m_Generics.m_ConcreteBorrowChecks
        << ",\"verdict_cache_reuses\":" << m_Generics.m_VerdictCacheReuses
        << ",\"partition_memo_reuses\":" << m_Generics.m_PartitionMemoReuses
        << ",\"reachable_instances\":" << m_Generics.m_ReachableInstances
        << ",\"async_poll_helpers\":" << m_Generics.m_AsyncPollHelpers
        << ",\"keys_recomputed\":" << m_Generics.m_KeysRecomputed
        << ",\"keys_delta_reused\":" << m_Generics.m_KeysDeltaReused
        << ",\"body_sharing_eligible\":" << m_Generics.m_BodySharingEligible
        << ",\"body_sharing_shared\":" << m_Generics.m_BodySharingShared << ",\"top_fan_out\":[";
    for (size_t idx = 0; idx < m_Generics.m_TopFanOut.size(); ++idx)
    {
        out << (idx ? "," : "")
            << "{\"template\":" << Agni::Support::JsonString(m_Generics.m_TopFanOut[idx].m_TemplateId)
            << ",\"count\":" << m_Generics.m_TopFanOut[idx].m_Count << '}';
    }
    out << "]}";
    const auto& sn = m_Snapshots;
    out << ",\"snapshots\":{\"attempted_units\":" << sn.m_AttemptedUnits << ",\"consumed_units\":" << sn.m_ConsumedUnits
        << ",\"source_bytes\":" << sn.m_SourceBytes << ",\"bytes_decoded\":" << sn.m_BytesDecoded
        << ",\"replace_bit_ast_decodes_avoided\":" << sn.m_ReplaceBitAstDecodesAvoided
        << ",\"dag_packages\":" << sn.m_DagPackages << ",\"dag_levels\":" << sn.m_DagLevels
        << ",\"physical_validations_reused\":" << sn.m_PhysicalValidationsReused << ",\"lookup_ms\":" << sn.m_LookupMs
        << ",\"hydrate_ms\":" << sn.m_HydrateMs << ",\"fallback_ms\":" << sn.m_FallbackMs
        << ",\"serialize_ms\":" << sn.m_SerializeMs << ",\"reparse_ms\":" << sn.m_ReparseMs
        << ",\"outcomes\":{\"disabled\":" << sn.m_Disabled << ",\"ineligible\":" << sn.m_Ineligible
        << ",\"absent\":" << sn.m_Absent << ",\"context_mismatch\":" << sn.m_ContextMismatch
        << ",\"upstream_mismatch\":" << sn.m_UpstreamMismatch << ",\"source_mismatch\":" << sn.m_SourceMismatch
        << ",\"warnings\":" << sn.m_Warnings << ",\"deserialization_error\":" << sn.m_DeserializationError
        << ",\"hydrate_failed\":" << sn.m_HydrateFailed << ",\"reclaim_failed\":" << sn.m_ReclaimFailed
        << ",\"accepted_std\":" << sn.m_AcceptedStd << ",\"accepted_pkg\":" << sn.m_AcceptedPkg
        << ",\"published_pkg\":" << sn.m_PublishedPkg << "}}";
    const auto& lq = m_LoweringQueries;
    out << ",\"lowering_queries\":{\"mode\":" << Agni::Support::JsonString(lq.m_Mode)
        << ",\"functions\":" << lq.m_Functions << ",\"edges\":" << lq.m_Edges
        << ",\"inline_caller_queries\":" << lq.m_InlineCallerQueries
        << ",\"closure_spec_queries\":" << lq.m_ClosureSpecQueries
        << ",\"inline_ast_walks_avoided\":" << lq.m_InlineAstWalksAvoided
        << ",\"closure_ast_walks_avoided\":" << lq.m_ClosureAstWalksAvoided
        << ",\"fallback_queries\":" << lq.m_FallbackQueries << ",\"build_ms\":" << lq.m_BuildMs << '}';
    const auto& cu = m_CrossUnitCost;
    out << ",\"cross_unit_cost\":{\"active\":" << (cu.m_Active ? "true" : "false")
        << ",\"evaluated\":" << cu.m_Evaluated << ",\"agreed\":" << cu.m_Agreed
        << ",\"byte_only_accepts\":" << cu.m_ByteOnlyAccepts
        << ",\"structural_only_accepts\":" << cu.m_StructuralOnlyAccepts
        << ",\"combined_accepts\":" << cu.m_CombinedAccepts << ",\"avg_score\":" << cu.m_AvgScore
        << ",\"compute_ms\":" << cu.m_ComputeMs << '}';
    if (DaemonIsServerProcess())
    {
        out << ",\"daemon_budget\":" << FormatDaemonBudgetSummaryJson(DaemonGetBudgetSnapshot());
    }
    const auto k_SchedStats = DefaultAdmissionBudget().Snapshot();
    const auto k_SchedStages = SnapshotStageSchedules();
    out << ",\"scheduler\":{\"coop_admission\":" << (CoopAdmissionEnabled() ? "true" : "false")
        << ",\"micro_batch\":" << (MicroBatchEnabled() ? "true" : "false")
        << ",\"trace_enabled\":" << (SchedulerTraceEnabled() ? "true" : "false")
        << ",\"cpu_capacity\":" << k_SchedStats.m_CpuCapacity
        << ",\"transient_memory_capacity_bytes\":" << k_SchedStats.m_TransientMemoryCapacityBytes
        << ",\"active_cpu_permits\":" << k_SchedStats.m_ActiveCpuPermits
        << ",\"peak_cpu_permits\":" << k_SchedStats.m_PeakCpuPermits
        << ",\"active_transient_bytes\":" << k_SchedStats.m_ActiveTransientBytes
        << ",\"peak_transient_bytes\":" << k_SchedStats.m_PeakTransientBytes
        << ",\"total_leases\":" << k_SchedStats.m_TotalLeases
        << ",\"memory_clamped_leases\":" << k_SchedStats.m_MemoryClampedLeases
        << ",\"forward_progress_fallbacks\":" << k_SchedStats.m_ForwardProgressFallbacks << ",\"stages\":[";
    for (size_t idx = 0; idx < k_SchedStages.size(); ++idx)
    {
        const auto& stage = k_SchedStages[idx];
        out << (idx ? "," : "") << "{\"stage\":" << Agni::Support::JsonString(stage.m_Stage)
            << ",\"resource_class\":" << Agni::Support::JsonString(ResourceClassName(stage.m_ResourceClass))
            << ",\"requested_workers\":" << stage.m_RequestedWorkers
            << ",\"admitted_workers\":" << stage.m_AdmittedWorkers
            << ",\"peak_active_workers\":" << stage.m_PeakActiveWorkers << ",\"tasks_total\":" << stage.m_TasksTotal
            << ",\"batches_dispatched\":" << stage.m_BatchesDispatched << ",\"queue_wait_us\":" << stage.m_QueueWaitUs
            << ",\"work_us\":" << stage.m_WorkUs << ",\"wall_us\":" << stage.m_WallUs
            << ",\"idle_worker_us\":" << stage.m_IdleWorkerUs << ",\"critical_task_us\":" << stage.m_CriticalTaskUs
            << ",\"bytes_reserved\":" << stage.m_BytesReserved << ",\"local_fallbacks\":" << stage.m_LocalFallbacks
            << ",\"failures\":" << stage.m_Failures
            << ",\"micro_batched\":" << (stage.m_MicroBatched ? "true" : "false") << '}';
    }
    out << "]}";
    out << ",\"memory\":{\"peak_rss_bytes\":" << k_Mem.m_PeakRssBytes
        << ",\"working_set_bytes\":" << k_Mem.m_WorkingSetBytes << "}}\n";
    return out.str();
}

auto Timings::WriteCompanionDetail(const Fs::path& timingsPath, bool llvmLoaded) const
    -> std::expected<void, std::string>
{
    if (timingsPath.empty())
    {
        return {};
    }
    const auto k_DetailEnv = TryEnvironmentValue("AGNI_INTERNAL_TIMINGS_DETAIL");
    if (!k_DetailEnv || !*k_DetailEnv || **k_DetailEnv != "1")
    {
        return {};
    }
    Fs::path detailPath = timingsPath;
    detailPath += ".detail.json";
    return TryWriteWholeFile(detailPath, DetailJson(llvmLoaded));
}

auto Timings::NestedStage(const std::string& name) -> bool
{
    return name.find('.') != std::string::npos || name == "llvm_ir" || name == "object_generation" ||
           name == "llvm_passes" || name == "llvm_mc_emit" || name == "fast_x64" || name == "sink_check" ||
           name == "summary_write";
}

auto Timings::DriverOrigin(std::chrono::steady_clock::time_point start) -> std::string
{
    const auto k_Now = std::chrono::steady_clock::now();
    const auto k_Ns = std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
    return std::to_string(k_Ns) + ':' +
           std::to_string(std::chrono::duration<double, std::milli>(k_Now - start).count());
}

void Timings::AdoptDriverOrigin()
{
    const auto k_Value = TryEnvironmentValue("AGNI_INTERNAL_TIMINGS_ORIGIN");
    if (!k_Value || !*k_Value)
    {
        return;
    }
    // The origin is for this compiler request only: drop it so linkers / tools it spawns never
    // inherit it.
#ifdef _WIN32
    _putenv_s("AGNI_INTERNAL_TIMINGS_ORIGIN", ""); // an empty value removes it
#else
    ::unsetenv("AGNI_INTERNAL_TIMINGS_ORIGIN");
#endif
    // steady_clock is one system-wide monotonic clock on both hosts (QPC, CLOCK_MONOTONIC), so a
    // parent's reading is comparable here. Malformed or future values are ignored.
    const auto k_Colon = (*k_Value)->find(':');
    if (k_Colon == std::string::npos)
    {
        return;
    }
    // A hand-set bad value only loses the driver split.
    const std::string& text = **k_Value;
    long long ns = 0;
    double driverMs = 0;
    const char* const k_Begin = text.c_str();
    const char* const k_End = k_Begin + text.size();
    const auto k_ParsedNs = std::from_chars(k_Begin, k_Begin + k_Colon, ns);
    const auto k_ParsedMs = std::from_chars(k_Begin + k_Colon + 1, k_End, driverMs);
    if (k_ParsedNs.ec != std::errc() || k_ParsedNs.ptr != k_Begin + k_Colon || k_ParsedMs.ec != std::errc() ||
        k_ParsedMs.ptr != k_End)
    {
        return;
    }
    const std::chrono::steady_clock::time_point k_Start{
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(ns))};
    if (k_Start > m_Origin || driverMs < 0)
    {
        return;
    }
    m_Origin = k_Start;
    m_Stages["driver"] += driverMs;
}

auto MakeNoopToolchain(const Fs::path& compiler, std::string_view buildId) -> NoopToolchain
{
    NoopToolchain result;
    result.m_BuildId = buildId;
    const auto k_Missing = TryEnvironmentValue("AGNI_INTERNAL_MISSING_TOOL").value_or(std::nullopt);
    // Code generation runs in process (fast-builds P1b 11a): the configured LLVM library is the
    // code generator. Its path, size and mtime identify it without loading it (a cache hit never
    // maps LLVM, D19), so the key names the configured version, not LLVMGetVersion; a loaded
    // library of another major version fails on first use.
    const Fs::path k_LlvmLibrary = NativeTools::Library(false);
    std::error_code unreadable;
    const auto k_LlvmSize = Fs::file_size(k_LlvmLibrary, unreadable);
    const auto k_LlvmTime = unreadable ? Fs::file_time_type{} : Fs::last_write_time(k_LlvmLibrary, unreadable);
    const bool k_LlvmOverride = NativeTools::IsExplicitEnvSet("AGNI_LLVM_LIBRARY");
    const bool k_ClangOverride = NativeTools::IsExplicitEnvSet("AGNI_CLANG");
    const bool k_LldOverride = NativeTools::IsExplicitEnvSet("AGNI_LLD");
    const bool k_ArOverride = NativeTools::IsExplicitEnvSet("AGNI_LLVM_AR");
    const auto k_Mode = NativeTools::ToolchainModeName();
    result.m_LlvmMissing = k_LlvmLibrary.empty() || static_cast<bool>(unreadable) || k_Missing == "llvm";
    result.m_Llvm = std::string(AGNI_LLVM_VERSION) + "\n" + k_LlvmLibrary.string() + "\n" + std::to_string(k_LlvmSize) +
                    "\n" + std::to_string(k_LlvmTime.time_since_epoch().count()) +
                    "\ntoolchain_mode=" + std::string(k_Mode) +
                    "\nllvm_provider=" + (k_LlvmOverride ? std::string("custom") : std::string(k_Mode));
    std::string environment;
    for (const auto* name : {"CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "COMPILER_PATH",
                             "GCC_EXEC_PREFIX", "LIBRARY_PATH", "LIB", "LIBPATH", "INCLUDE", "CL", "_CL_",
                             // lld-link reads extra options from these, like cl.exe from CL / _CL_.
                             "LINK", "_LINK_"})
    {
        if (IsRunnerEnvKey(name))
        {
            continue;
        }
        auto value = TryEnvironmentValue(name).value_or(std::nullopt);
        AppendTaggedKeyField(environment, name, value ? Fingerprint(*value) : std::string_view("unset"));
    }
    const auto k_Linker = NativeTools::Linker();
    const auto k_Clang = NativeTools::Clang();
    const auto k_Archive = NativeTools::Archiver();
    AppendTaggedKeyField(environment, "toolchain_mode", k_Mode);
    if (k_Mode == "bundled")
    {
        AppendTaggedKeyField(environment, "toolchain_manifest",
                             NativeTools::Identity(NativeTools::BundledManifestPath()));
        AppendTaggedKeyField(environment, "toolchain_id", NativeTools::BundledToolchainId());
    }
    AppendTaggedKeyField(environment, "llvm_provider", k_LlvmOverride ? "custom" : k_Mode);
    AppendTaggedKeyField(environment, "clang_provider", k_ClangOverride ? "custom" : k_Mode);
    AppendTaggedKeyField(environment, "lld_provider", k_LldOverride ? "custom" : k_Mode);
    AppendTaggedKeyField(environment, "ar_provider", k_ArOverride ? "custom" : k_Mode);
    AppendTaggedKeyField(environment, "clang", NativeTools::Identity(k_Clang));
    AppendTaggedKeyField(environment, "archive", NativeTools::Identity(k_Archive));
    AppendTaggedKeyField(environment, "sdk",
                         k_Mode == "bundled" ? "bundled" : (NativeTools::UseCapturedSdk() ? "captured" : "host"));
#ifdef _WIN32
    if (!NativeTools::UseCapturedSdk() && k_Mode != "bundled" &&
        TryEnvironmentValue("LIB").value_or(std::nullopt).value_or("").empty())
    {
        for (const auto& path : NativeTools::InstalledWindowsSdk().m_Libraries)
        {
            AppendTaggedKeyField(environment, "host-lib", path.string());
        }
    }
#endif
    result.m_Environment = Fingerprint(environment);
    const bool k_ClangOverrideInvalid = k_ClangOverride && k_Clang.empty();
    const bool k_LldOverrideInvalid = k_LldOverride && k_Linker.empty();
#ifdef _WIN32
    // Pure Agni MSVC executables require lld-link, not unconditional clang.exe.
    // Explicit invalid AGNI_CLANG / AGNI_LLD overrides must still fail with E9000.
    result.m_LinkerMissing =
        k_Linker.empty() || k_Missing == "linker" || k_LldOverrideInvalid || k_ClangOverrideInvalid;
#else
    result.m_LinkerMissing = k_Linker.empty() || k_Missing == "linker" || k_LldOverrideInvalid ||
                             k_ClangOverrideInvalid || (!NativeTools::UseCapturedSdk() && k_Clang.empty());
#endif
    if (!result.m_LinkerMissing)
    {
        result.m_Linker = NativeTools::Identity(k_Linker);
    }
    // Keep the resolved executable metadata as well as its verified build ID.
    // The resolved file: a symlinked Agni executable retargeted to another build must not keep the
    // old identity just because the link path stayed.
    std::error_code compilerError;
    auto path = Fs::canonical(compiler, compilerError);
    if (compilerError)
    {
        compilerError.clear();
        path = Fs::absolute(compiler, compilerError).lexically_normal();
    }
    const auto k_Size = compilerError ? 0 : Fs::file_size(path, compilerError);
    const auto k_Time = compilerError ? Fs::file_time_type{} : Fs::last_write_time(path, compilerError);
    if (!compilerError)
    {
        result.m_Compiler =
            path.string() + '\n' + std::to_string(k_Size) + '\n' + std::to_string(k_Time.time_since_epoch().count());
    }
    return result;
}

void AppendTaggedKeyField(std::string& out, std::string_view tag, std::string_view value)
{
    out += std::to_string(tag.size());
    out.push_back(':');
    out += tag;
    out.push_back('=');
    out += std::to_string(value.size());
    out.push_back(':');
    out += value;
    out.push_back('\n');
}

auto IsRunnerEnvKey(std::string_view key) noexcept -> bool
{
    auto const k_StartsNoCase = [](std::string_view text, std::string_view prefix) noexcept -> bool
    {
        if (text.size() < prefix.size())
        {
            return false;
        }
        for (size_t i = 0; i < prefix.size(); ++i)
        {
            unsigned char lhs = static_cast<unsigned char>(text[i]);
            unsigned char rhs = static_cast<unsigned char>(prefix[i]);
            if (lhs >= 'a' && lhs <= 'z')
            {
                lhs = static_cast<unsigned char>(lhs - 'a' + 'A');
            }
            if (rhs >= 'a' && rhs <= 'z')
            {
                rhs = static_cast<unsigned char>(rhs - 'a' + 'A');
            }
            if (lhs != rhs)
            {
                return false;
            }
        }
        return true;
    };
    auto const k_EqualsNoCase = [&](std::string_view lhs, std::string_view rhs) noexcept -> bool
    {
        return lhs.size() == rhs.size() && k_StartsNoCase(lhs, rhs);
    };
    return k_EqualsNoCase(key, "AGNI_RUNNER") || k_StartsNoCase(key, "AGNI_RUNNER_") || k_StartsNoCase(key, "QEMU_");
}

auto ResolveRuntimeVariantKey(std::string_view option, bool trace, std::string_view sanitize) -> std::string
{
    if (SanitizeKeyHasAddress(sanitize))
    {
        return "ASAN";
    }
    const std::string_view k_First = sanitize.substr(0, sanitize.find(' '));
    if (k_First == "thread")
    {
        return "TSAN";
    }
    const bool k_Optimized = !option.starts_with("-O0");
    if (k_Optimized)
    {
        return trace ? "O2_TRACE" : "O2";
    }
    return trace ? "O0_TRACE" : "O0";
}

auto ResolveEffectiveCpuAndFeatures(const TargetDescription& target, std::string_view cpu,
                                    const std::vector<std::string>& featureChanges, std::string_view sanitizeFallback)
    -> std::pair<std::string, std::string>
{
    std::string effectiveCpu(cpu);
    std::vector<std::string> changes = featureChanges;
    // Legacy callers encode CPU/feature overrides inside m_Sanitize as
    // `build=cpu:<name>;target-features:+a,-b`.
    if (effectiveCpu.empty() && changes.empty() && !sanitizeFallback.empty())
    {
        const size_t k_BuildPos = sanitizeFallback.find("build=");
        if (k_BuildPos != std::string_view::npos)
        {
            const size_t k_End = sanitizeFallback.find(' ', k_BuildPos);
            std::string_view spec = k_End == std::string_view::npos
                                        ? sanitizeFallback.substr(k_BuildPos + 6)
                                        : sanitizeFallback.substr(k_BuildPos + 6, k_End - (k_BuildPos + 6));
            while (!spec.empty())
            {
                const size_t k_Semi = spec.find(';');
                const std::string_view k_Part = k_Semi == std::string_view::npos ? spec : spec.substr(0, k_Semi);
                if (k_Part.starts_with("cpu:"))
                {
                    effectiveCpu = std::string(k_Part.substr(4));
                }
                else if (k_Part.starts_with("target-features:"))
                {
                    std::string_view list = k_Part.substr(16);
                    while (!list.empty())
                    {
                        const size_t k_Comma = list.find(',');
                        const std::string_view k_Item =
                            k_Comma == std::string_view::npos ? list : list.substr(0, k_Comma);
                        if (!k_Item.empty())
                        {
                            changes.emplace_back(k_Item);
                        }
                        if (k_Comma == std::string_view::npos)
                        {
                            break;
                        }
                        list.remove_prefix(k_Comma + 1);
                    }
                }
                if (k_Semi == std::string_view::npos)
                {
                    break;
                }
                spec.remove_prefix(k_Semi + 1);
            }
        }
    }
    if (effectiveCpu.empty())
    {
        effectiveCpu = DefaultTargetCpu(target);
    }
    // Always compute sorted feature closure so omitted defaults never collapse across triples.
    const std::vector<std::string> k_Closed =
        effectiveCpu == "native" ? changes : StaticTargetFeatures(target, effectiveCpu, changes);
    std::string joined;
    for (size_t i = 0; i < k_Closed.size(); ++i)
    {
        if (i > 0)
        {
            joined.push_back(',');
        }
        joined += k_Closed[i];
    }
    return {std::move(effectiveCpu), std::move(joined)};
}

namespace
{
auto ExtractJsonStringField(std::string_view json, std::string_view key) -> std::string
{
    const std::string k_Needle = "\"" + std::string(key) + "\"";
    size_t pos = json.find(k_Needle);
    if (pos == std::string_view::npos)
    {
        return {};
    }
    pos = json.find(':', pos + k_Needle.size());
    if (pos == std::string_view::npos)
    {
        return {};
    }
    pos = json.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string_view::npos)
    {
        return {};
    }
    if (json[pos] == '"')
    {
        std::string out;
        for (size_t i = pos + 1; i < json.size(); ++i)
        {
            const char k_C = json[i];
            if (k_C == '\\' && i + 1 < json.size())
            {
                out.push_back(json[++i]);
                continue;
            }
            if (k_C == '"')
            {
                return out;
            }
            out.push_back(k_C);
        }
        return {};
    }
    const size_t k_End = json.find_first_of(",}\r\n \t", pos);
    return std::string(json.substr(pos, k_End == std::string_view::npos ? std::string_view::npos : k_End - pos));
}

auto StatMetadataStamp(const Fs::path& path, StatIndex* statIndex) -> std::string
{
    std::error_code ec;
    if (!Fs::is_regular_file(path, ec) || ec)
    {
        return "missing";
    }
    if (statIndex)
    {
        return statIndex->RawFingerprintOf(path).value_or("unreadable");
    }
    return TryFileFingerprint(path).value_or("unreadable");
}
} // namespace

auto ReadTargetSdkCacheStamp(const TargetDescription& target, std::string_view explicitSdkPath, StatIndex* statIndex)
    -> TargetSdkCacheStamp
{
    TargetSdkCacheStamp result;
    std::string sdkPath(explicitSdkPath);
    if (sdkPath.empty() && !NativeTargetAvailable(target))
    {
        if (const auto k_Env = TryEnvironmentValue("AGNI_TARGET_SDK").value_or(std::nullopt); k_Env && !k_Env->empty())
        {
            sdkPath = *k_Env;
        }
    }
    if (sdkPath.empty() && NativeTools::ToolchainModeName() != "system")
    {
        const Fs::path k_BundledTargets = NativeTools::BundledTargetsRoot();
        if (!k_BundledTargets.empty() && target.m_Name != nullptr)
        {
            const Fs::path k_Candidate = k_BundledTargets / target.m_Name;
            std::error_code candEc;
            if (Fs::is_regular_file(k_Candidate / "target-sdk.json", candEc) && !candEc)
            {
                sdkPath = k_Candidate.string();
            }
        }
    }
    if (sdkPath.empty())
    {
        return result;
    }
    std::error_code ec;
    const Fs::path k_Abs = Fs::absolute(Fs::path(sdkPath), ec);
    const Fs::path k_Root = (ec ? Fs::path(sdkPath) : k_Abs).lexically_normal();
    result.m_SdkRoot = k_Root.generic_string();
    const Fs::path k_ManifestPath = k_Root / "target-sdk.json";
    // Read ONLY target-sdk.json + stat metadata of declared files (NO recursive sysroot walk!).
    const auto k_ManifestRead = ReadBounded(k_ManifestPath, 1U << 20U);
    if (k_ManifestRead.m_Status != BoundedRead::Status::Ok)
    {
        result.m_Generation = "missing";
        result.m_UsedFilesStamp = "manifest_missing";
        return result;
    }
    result.m_Available = true;
    result.m_Generation = Fingerprint(k_ManifestRead.m_Text);
    result.m_RuntimeAbi = ExtractJsonStringField(k_ManifestRead.m_Text, "runtimeAbi");
    if (result.m_RuntimeAbi.empty())
    {
        result.m_RuntimeAbi = "1";
    }
    std::string used;
    AppendTaggedKeyField(used, "manifest_meta", StatMetadataStamp(k_ManifestPath, statIndex));
    const std::string k_InventoryRel = ExtractJsonStringField(k_ManifestRead.m_Text, "inventory");
    auto const k_SafeRel = [](std::string_view rel) -> bool
    {
        if (rel.empty())
        {
            return false;
        }
        const Fs::path k_P(rel);
        if (k_P.is_absolute() || k_P.has_root_name() || k_P.has_root_directory())
        {
            return false;
        }
        for (const auto& part : k_P)
        {
            if (part == "..")
            {
                return false;
            }
        }
        return true;
    };
    const Fs::path k_InventoryPath = k_SafeRel(k_InventoryRel) ? (k_Root / k_InventoryRel) : (k_Root / "files.json");
    // Do not walk sysroot; only stat the declared inventory file itself.
    AppendTaggedKeyField(used, "inventory_meta", StatMetadataStamp(k_InventoryPath, statIndex));
    const std::string k_BuiltinsRel = ExtractJsonStringField(k_ManifestRead.m_Text, "builtins");
    if (k_SafeRel(k_BuiltinsRel))
    {
        AppendTaggedKeyField(used, "builtins_meta", StatMetadataStamp(k_Root / k_BuiltinsRel, statIndex));
    }
    result.m_UsedFilesStamp = Fingerprint(used);
    return result;
}

auto NoopToolchain::Identity() const -> std::string
{
    std::string out = "agni-noop-toolchain-3\n";
    AppendTaggedKeyField(out, "build_id", m_BuildId);
    AppendTaggedKeyField(out, "llvm", m_Llvm);
    AppendTaggedKeyField(out, "compiler", m_Compiler);
    AppendTaggedKeyField(out, "environment", m_Environment);
    AppendTaggedKeyField(out, "linker", m_Linker);
    return out;
}

auto OptOption(int level) -> std::string
{
    std::string option = "-O" + std::to_string(level);
    if (level == 1)
    {
        if (auto const k_Recipe = O1PipelineOverride(); !k_Recipe.empty())
        {
            // A refused recipe never builds (EmitObject: malformed), so its fixed spelling
            // keys nothing a valid recipe could reuse, and no newline reaches a fingerprint.
            option += O1PipelineValid(k_Recipe) ? "[" + k_Recipe + "]" : std::string("[!malformed]");
        }
    }
    return option;
}

auto CacheSlot(const std::string& sourcePath, const Fs::path& destination, const std::string& option, bool trace,
               const std::string& sanitize, const std::string& lto) -> Fs::path
{
    // H1.5 (D509): a sanitizer set gets its own slot; off keeps the slot name it always had.
    // R10.3: `--lto=thin` gets its own slot and ThinLTO cache dir.
    // agni-cache-6: canonical length-delimited tagged encoding prevents delimiter collisions
    // and misses old incompatible agni-cache-5 slots cleanly.
    std::string key = "agni-cache-6\n";
    AppendTaggedKeyField(key, "source", sourcePath);
    AppendTaggedKeyField(key, "dest", destination.string());
    AppendTaggedKeyField(key, "opt", option);
    AppendTaggedKeyField(key, "trace", trace ? "1" : "0");
    if (!sanitize.empty())
    {
        AppendTaggedKeyField(key, "sanitize", sanitize);
    }
    if (!lto.empty())
    {
        AppendTaggedKeyField(key, "lto", lto);
    }
    return Fs::path("cache") / Fingerprint(key);
}

// The default cache root is relative to the working directory, possibly an untrusted checkout
// that ships `.crux` (or anything below it) as a link: staging is emptied with remove_all and
// artifacts are renamed into the slot, so a link anywhere on the way would delete or write
// outside the tree, and a linked slot would be read as a cache. Refuse before anything is
// created, read or removed there. A relative root is checked from its first component; an
// absolute (user-chosen) root from its own last component. The slot's ir/ directory
// (--emit-llvm, D35) and the object store `objects/` (D40) are written through the same way.
auto TryCheckCacheLinks(const Fs::path& cacheRoot, const Fs::path& slot) -> std::expected<void, std::string>
{
    for (const auto& leaf : {slot / "staging", slot / "ir", slot / "thinlto-cache", slot / "dev-deps-sidecar",
                             slot / "cgu-key-delta.v1", Fs::path("objects"), Fs::path("bundles"), Fs::path("dev-deps"),
                             Fs::path("embedded-runtime"), Fs::path("stat-index.v1")})
    {
        auto root = cacheRoot.lexically_normal();
        if (!root.has_filename() && root.has_relative_path())
        {
            root = root.parent_path(); // "dir/" -> "dir"
        }
        std::expected<void, std::string> ok;
        if (root.is_relative())
        {
            ok = TryRequireNoLinks({}, root / leaf, "cache directory");
        }
        else if (root.has_relative_path())
        {
            ok = TryRequireNoLinks(root.parent_path(), root.filename() / leaf, "cache directory");
        }
        else
        {
            ok = TryRequireNoLinks(root, leaf, "cache directory");
        }
        if (!ok)
        {
            return ok;
        }
    }
    return {};
}

// Everything outside the sources that shapes the build: toolchain (compiler, LLVM, environment,
// linker), target, options, the source plan as resolved, roots.
namespace
{
auto BuildNoopContextFields(const NoopRequest& request, StatIndex* statIndex, std::error_code* outEc)
    -> std::optional<std::vector<std::string>>
{
    if (!request.m_Target || !request.m_Target->m_LlvmTriple)
    {
        return std::nullopt;
    }
    const auto& output = request.m_RequestedOutput;
    auto const k_AbsPath = [&](const Fs::path& p)
    {
        return outEc ? Fs::absolute(p, *outEc) : Fs::absolute(p);
    };
    const auto k_ModuleRootAbs = k_AbsPath(request.m_ModuleRoot);
    if (outEc && *outEc)
    {
        return std::nullopt;
    }
    const auto k_Cwd = output.empty() ? (outEc ? Fs::current_path(*outEc) : Fs::current_path()) : Fs::path();
    if (outEc && *outEc)
    {
        return std::nullopt;
    }
    const auto k_CacheRootAbs = k_AbsPath(request.m_CacheRoot);
    if (outEc && *outEc)
    {
        return std::nullopt;
    }
    // agni-input-6: canonical length-delimited tagged context fields.
    // Includes triple, data layout, effective CPU & feature closure (defaults never collapse across
    // triples), backend, reloc, code model, PIC, runtime ABI/variant, SDK generation & used-file
    // stat stamp (no recursive sysroot walk), search roots, link flags, and header closure.
    // Runner & runner environment variables are STRICTLY excluded from codegen/link identity.
    const auto [k_EffectiveCpu, k_EffectiveFeatures] =
        ResolveEffectiveCpuAndFeatures(*request.m_Target, request.m_Cpu, request.m_TargetFeatures, request.m_Sanitize);
    const std::string k_RuntimeVariant =
        request.m_RuntimeVariant.empty()
            ? ResolveRuntimeVariantKey(request.m_Option, request.m_Trace, request.m_Sanitize)
            : request.m_RuntimeVariant;
    const TargetSdkCacheStamp k_SdkStamp =
        request.m_SdkGeneration.empty() ? ReadTargetSdkCacheStamp(*request.m_Target, request.m_SdkRoot, statIndex)
                                        : TargetSdkCacheStamp{request.m_SdkRoot, request.m_SdkGeneration,
                                                              request.m_SdkUsedFilesStamp, request.m_RuntimeAbi, true};
    const std::string_view k_SanitizeSet =
        std::string_view(request.m_Sanitize).substr(0, std::string_view(request.m_Sanitize).find(' '));
    const std::string k_EffectiveBackend =
        request.m_Backend.empty()
            ? ResolveBackendKey(BackendFromEnvironment(), request.m_Option, request.m_Debug,
                                SanitizerSet(k_SanitizeSet).has_value(), request.m_Library, *request.m_Target, false)
            : request.m_Backend;
    const std::string_view k_DataLayout =
        request.m_Target->m_LlvmDatalayout ? std::string_view(request.m_Target->m_LlvmDatalayout) : std::string_view{};
    std::vector<std::string> fields;
    fields.reserve(48 + request.m_LinkArchives.size() + request.m_SearchRoots.size() + request.m_LinkFlags.size());
    auto const k_Push = [&](std::string_view tag, std::string_view value)
    {
        std::string entry;
        AppendTaggedKeyField(entry, tag, value);
        fields.push_back(std::move(entry));
    };
    fields.emplace_back("agni-input-6");
    k_Push("conditions", request.m_Conditions);
    k_Push("debug", request.m_Debug);
    k_Push("remap", request.m_Remap);
    k_Push("toolchain", request.m_Toolchain.Identity());
    k_Push("target_name", request.m_Target->m_Name ? request.m_Target->m_Name : "");
    k_Push("target_triple", request.m_Target->m_LlvmTriple);
    k_Push("data_layout", k_DataLayout);
    k_Push("target_json", TargetDescriptionJson(*request.m_Target));
    k_Push("cpu_effective", k_EffectiveCpu);
    k_Push("features_effective", k_EffectiveFeatures);
    k_Push("option", request.m_Option);
    k_Push("trace", request.m_Trace ? "1" : "0");
    k_Push("backend", k_EffectiveBackend);
    k_Push("reloc", request.m_RelocationModel);
    k_Push("code_model", request.m_CodeModel);
    k_Push("pic", request.m_Pic ? "1" : "0");
    k_Push("runtime_abi",
           k_SdkStamp.m_Available && !k_SdkStamp.m_RuntimeAbi.empty() ? k_SdkStamp.m_RuntimeAbi : request.m_RuntimeAbi);
    k_Push("runtime_variant", k_RuntimeVariant);
    if (!k_SdkStamp.m_SdkRoot.empty() || !k_SdkStamp.m_Generation.empty())
    {
        k_Push("sdk_root", k_SdkStamp.m_SdkRoot);
        k_Push("sdk_generation", k_SdkStamp.m_Generation);
        k_Push("sdk_used_stamp", k_SdkStamp.m_UsedFilesStamp);
    }
    if (!request.m_HeaderClosureStamp.empty())
    {
        k_Push("header_closure", request.m_HeaderClosureStamp);
    }
    for (const auto& root : request.m_SearchRoots)
    {
        k_Push("search_root", root);
    }
    for (const auto& flag : request.m_LinkFlags)
    {
        k_Push("link_flag", flag);
    }
    k_Push("borrow_work_scale", std::to_string(request.m_BorrowWorkScale));
    k_Push("source", request.m_SourcePath);
    k_Push("module_root", k_ModuleRootAbs.lexically_normal().string());
    k_Push("output", output.string());
    k_Push("cwd", output.empty() ? k_Cwd.string() : std::string());
    k_Push("cache_root", k_CacheRootAbs.lexically_normal().string());
    for (const auto* name : {"AGNI_INTERNAL_SOURCE_LIMIT", "AGNI_INTERNAL_METADATA_LIMIT", "AGNI_INTERNAL_EMBED_LIMIT",
                             "AGNI_INTERNAL_LINK_RSP_THRESHOLD", "AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT",
                             // The frontend stack (stack.hpp): a smaller one may fail a build that passed.
                             "AGNI_INTERNAL_STACK_SIZE", "AGNI_INTERNAL_STACK_THREAD"})
    {
        k_Push(name, TryEnvironmentValue(name).value_or(std::nullopt).value_or("\x01unset"));
    }
    if (!request.m_Sanitize.empty())
    {
        k_Push("sanitize", request.m_Sanitize);
    }
    if (!request.m_UnsafeChecks.empty())
    {
        k_Push("unsafe_checks", request.m_UnsafeChecks);
    }
    // D-C37: the test-only vendored metadata / root overrides change the link; appended only
    // when set.
    for (const char* name : {"AGNI_INTERNAL_VENDOR_LINKS", "AGNI_INTERNAL_VENDOR_ROOT"})
    {
        if (const auto k_Value = TryEnvironmentValue(name).value_or(std::nullopt); k_Value && !k_Value->empty())
        {
            k_Push(name, *k_Value);
        }
    }
    for (const auto& archive : request.m_LinkArchives)
    {
        std::error_code ec;
        const auto k_Abs = Fs::weakly_canonical(Fs::path(archive), ec);
        std::string digest = "missing";
        if (!ec && Fs::is_regular_file(k_Abs, ec))
        {
            if (statIndex)
            {
                digest = statIndex->RawFingerprintOf(k_Abs).value_or("missing");
            }
            else
            {
                digest = TryFileFingerprint(k_Abs).value_or("missing");
            }
        }
        std::string archiveEntry = archive;
        archiveEntry.push_back(':');
        archiveEntry += digest;
        k_Push("archive", archiveEntry);
    }
    if (request.m_LinkCpp)
    {
        k_Push("cpp", "1");
    }
    if (!request.m_Lto.empty())
    {
        k_Push("lto", request.m_Lto);
    }
    if (request.m_DevSharedDeps)
    {
        k_Push("dev_shared_deps", "1");
        for (const auto& pkg : request.m_SharedDepPackages)
        {
            k_Push("shared_dep_pkg", pkg);
        }
    }
    if (!request.m_TestFilter.empty())
    {
        k_Push("test_filter", request.m_TestFilter);
    }
    if (const auto* plan = request.m_SourcePlan)
    {
        k_Push("plan_identity", plan->m_Identity);
        k_Push("plan_entry", plan->m_EntryPackage);
        for (const auto& [k_Id, k_Package] : plan->m_Packages)
        {
            k_Push("pkg_id", k_Id);
            k_Push("pkg_root", k_Package.m_Root.string());
            k_Push("pkg_src", k_Package.m_SourceRoot.string());
            k_Push("pkg_entry", k_Package.m_Entry.string());
            k_Push("pkg_label", k_Package.m_Label);
            for (const auto& [k_Alias, k_TargetId] : k_Package.m_Dependencies)
            {
                std::string depEntry = k_Alias;
                depEntry.push_back('=');
                depEntry += k_TargetId;
                k_Push("pkg_dep", depEntry);
            }
            fields.emplace_back("\x01end");
        }
    }
    else
    {
        fields.emplace_back("\x01no plan");
    }
    return fields;
}

auto TryNoopManifestFile(const NoopRequest& request) -> std::optional<Fs::path>
{
    std::error_code ec;
    auto path = Fs::absolute(request.m_CacheRoot /
                                 CacheSlot(request.m_SourcePath, request.m_RequestedOutput, request.m_Option,
                                           request.m_Trace, request.m_Sanitize, request.m_Lto) /
                                 "input-manifest",
                             ec);
    if (ec)
    {
        return std::nullopt;
    }
    return path;
}
} // namespace

auto NoopContextFields(const NoopRequest& request, StatIndex* statIndex) -> std::vector<std::string>
{
    const auto k_Fields = BuildNoopContextFields(request, statIndex, nullptr);
    return k_Fields ? *k_Fields : std::vector<std::string>{};
}

auto TryNoopContextFields(const NoopRequest& request, StatIndex* statIndex) -> std::optional<std::vector<std::string>>
{
    std::error_code ec;
    return BuildNoopContextFields(request, statIndex, &ec);
}

auto NoopManifestFile(const NoopRequest& request) -> Fs::path
{
    return Fs::absolute(request.m_CacheRoot /
                        CacheSlot(request.m_SourcePath, request.m_RequestedOutput, request.m_Option, request.m_Trace,
                                  request.m_Sanitize, request.m_Lto) /
                        "input-manifest");
}

auto DebugPdbMissing(const TargetDescription& target, const std::string& debug, const Fs::path& output) -> bool
{
    // Only MSVC COFF links emit a separate `<output>.pdb` sidecar; GNU/UCRT embeds DWARF in the PE image.
    if (debug == "none" || std::string_view(target.m_Os) != "windows" || std::string_view(target.m_Abi) != "msvc")
    {
        return false;
    }
    auto pdb = output;
    pdb.replace_extension(".pdb");
    std::error_code ignored;
    return !Fs::is_regular_file(pdb, ignored);
}

auto LibraryKey(const std::string& kind, const std::string& header) -> std::string
{
    return "library=" + kind + (header.empty() ? "" : " header=" + header);
}

auto LibraryProductsMissing(const TargetDescription& target, const std::string& library, const std::string& header,
                            const std::string& debug, const Fs::path& output) -> bool
{
    if (!header.empty())
    {
        std::error_code ignored;
        if (!Fs::is_regular_file(header, ignored))
        {
            return true;
        }
    }
    if (library == "static")
    {
        return false;
    }
    if ((library == "shared" || library == "reloadable") && std::string_view(target.m_Os) == "windows")
    {
        auto implib = output;
        implib.replace_extension(".lib");
        std::error_code ignored;
        if (!Fs::is_regular_file(implib, ignored))
        {
            return true;
        }
    }
    if (library == "reloadable")
    {
        std::error_code ignored;
        return !Fs::is_regular_file(Fs::path(output.string() + ".reload"), ignored);
    }
    return DebugPdbMissing(target, debug, output);
}

auto SanitizeKeyHasAddress(std::string_view sanitize) -> bool
{
    // The key starts with the raw set (`address,fuzzer`), then ` `-separated parts (`target=`,
    // `test`, `libs=a,b`, ...) whose names are user text: only the set's own members count.
    // With no set the first part is one of those (`libs=x,address`), never a set: a set
    // spelling is lowercase letters and commas only.
    auto set = sanitize.substr(0, sanitize.find(' '));
    if (set.find_first_not_of("abcdefghijklmnopqrstuvwxyz,") != std::string_view::npos)
    {
        return false;
    }
    while (!set.empty())
    {
        const auto k_Comma = set.find(',');
        if (set.substr(0, k_Comma) == "address")
        {
            return true;
        }
        set = k_Comma == std::string_view::npos ? std::string_view() : set.substr(k_Comma + 1);
    }
    return false;
}

auto SanitizerRuntimeMissing(const TargetDescription& target, const std::string& sanitize, const Fs::path& output)
    -> bool
{
    if (!SanitizeKeyHasAddress(sanitize) || std::string_view(target.m_Os) != "windows")
    {
        return false;
    }
    const auto k_Configured = NativeTools::RuntimeFile(AGNI_ASAN_DLL);
    std::error_code error;
    const auto k_Copy = output.parent_path() / k_Configured.filename();
    const auto k_Size = Fs::file_size(k_Copy, error);
    if (error || !Fs::is_regular_file(k_Copy, error))
    {
        return true;
    }
    const auto k_Expected = Fs::file_size(k_Configured, error);
    return error || k_Size != k_Expected;
}

auto SanitizerNames() -> const std::vector<std::string_view>&
{
    static const std::vector<std::string_view> k_Names = {"address", "fuzzer", "address,fuzzer", "thread"};
    return k_Names;
}

auto SanitizerChoices(bool withNone, bool quote) -> std::string
{
    std::vector<std::string_view> names;
    if (withNone)
    {
        names.emplace_back("none");
    }
    names.insert(names.end(), SanitizerNames().begin(), SanitizerNames().end());
    std::string text;
    for (size_t i = 0; i < names.size(); ++i)
    {
        text += i == 0 ? "" : i + 1 == names.size() ? " or " : ", ";
        text += quote ? "\"" + std::string(names[i]) + "\"" : std::string(names[i]);
    }
    return text;
}

auto SanitizerSet(std::string_view spelling) -> std::optional<std::string>
{
    if (spelling == "fuzzer,address")
    {
        return std::string("address,fuzzer");
    }
    for (const auto k_Name : SanitizerNames())
    {
        if (spelling == k_Name)
        {
            return std::string(spelling);
        }
    }
    return std::nullopt;
}

auto BuildableSanitizers(const TargetDescription& target) -> std::vector<std::string>
{
    static const char* const k_Address[] = {AGNI_LINK_ASAN_ARGUMENTS nullptr};
    static const char* const k_Fuzzer[] = {AGNI_LINK_FUZZER_ARGUMENTS nullptr};
    static const char* const k_Both[] = {AGNI_LINK_ASAN_FUZZER_ARGUMENTS nullptr};
    static const char* const k_Thread[] = {AGNI_LINK_TSAN_ARGUMENTS nullptr};
    const std::string_view k_Os = target.m_Os;
    // The link lines are the host's: a target this host cannot build natively has none.
    // Windows ASan sets also need the runtime DLL (D510); Linux links static runtimes (D512).
    std::vector<std::string> sets;
    if (!NativeTargetAvailable(target) || (k_Os != "windows" && k_Os != "linux"))
    {
        return sets;
    }
    const bool k_Dll = k_Os != "windows" || !NativeTools::RuntimeFile(AGNI_ASAN_DLL).empty();
    if (NativeTools::SanitizerAvailable(k_Address) && k_Dll)
    {
        sets.emplace_back("address");
    }
    if (NativeTools::SanitizerAvailable(k_Fuzzer))
    {
        sets.emplace_back("fuzzer");
    }
    if (NativeTools::SanitizerAvailable(k_Both) && k_Dll)
    {
        sets.emplace_back("address,fuzzer");
    }
    // R8.2 (D-R8.11): TSan only on Linux (static runtime archive, like ASan's D512).
    if (NativeTools::SanitizerAvailable(k_Thread) && k_Os == "linux")
    {
        sets.emplace_back("thread");
    }
    return sets;
}

auto SanitizersJson(const TargetDescription& target) -> std::string
{
    std::string json = "[";
    for (const auto& set : BuildableSanitizers(target))
    {
        json += (json.size() > 1 ? "," : "") + Agni::Support::JsonString(set);
    }
    return json + "]";
}

auto BackendFromEnvironment() -> std::string
{
    auto value = TryAgniEnv("BACKEND").value_or(std::nullopt);
    return value && !value->empty() ? *value : std::string("auto");
}

auto DevSharedDepsFromEnvironment() -> bool
{
    const auto k_Value = TryAgniEnv("DEV_SHARED_DEPS").value_or(std::nullopt).value_or("");
    if (k_Value.empty() || k_Value == "0")
    {
        return false;
    }
    std::string lower;
    lower.reserve(k_Value.size());
    for (const char k_C : k_Value)
    {
        const auto k_U = static_cast<unsigned char>(k_C);
        lower.push_back((k_U >= 'A' && k_U <= 'Z') ? static_cast<char>(k_U + ('a' - 'A')) : static_cast<char>(k_U));
    }
    return lower == "1" || lower == "on" || lower == "true";
}

auto SharedLinkConfigured() -> bool
{
    static const char* const k_Captured[] = {AGNI_LINK_SHARED_ARGUMENTS nullptr};
    return k_Captured[0] != nullptr;
}

auto ResolveDevSharedDeps(std::optional<bool> cliFlag, int optLevel, std::string_view libraryKind,
                          std::string_view sanitize, bool noIncremental, bool verifyIncremental,
                          const TargetDescription& target) -> bool
{
    if (!SharedLinkConfigured() || (optLevel != 0 && optLevel != 1) ||
        (!libraryKind.empty() && libraryKind != "reloadable") || !sanitize.empty() || noIncremental ||
        IncrementalDisabledByEnvironment() || verifyIncremental)
    {
        return false;
    }
    if (TryEnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL").value_or(std::nullopt) ==
            std::optional<std::string>("1") ||
        TryEnvironmentValue("AGNI_INTERNAL_DISABLE_DEV_SHARED_DEPS").value_or(std::nullopt) ==
            std::optional<std::string>("1"))
    {
        return false;
    }
    const std::string_view k_Os(target.m_Os);
    if (k_Os != "windows" && k_Os != "linux")
    {
        return false;
    }
    return cliFlag.value_or(DevSharedDepsFromEnvironment());
}

namespace
{
constexpr std::string_view k_SidecarHeader = "agni-dev-deps-sidecar-1\n";
constexpr std::size_t k_SidecarMaxBytes = 8192;
constexpr std::uint64_t k_SidecarMaxRuntimeBytes = std::uint64_t{256} << 20U;

auto SidecarMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher h(secret);
    h.Update("agni-dev-deps-sidecar-mac-1\n");
    h.Update(body);
    return h.GetDigest();
}

auto ParseSidecarHex64(std::string_view text) -> std::optional<Digest>
{
    if (text.size() != k_HashSize * 2U)
    {
        return std::nullopt;
    }
    Digest out{};
    for (std::size_t i = 0; i < k_HashSize; ++i)
    {
        auto const k_Nib = [](char c) -> int
        {
            if (c >= '0' && c <= '9')
            {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f')
            {
                return 10 + (c - 'a');
            }
            return -1;
        };
        const int k_Hi = k_Nib(text[2U * i]);
        const int k_Lo = k_Nib(text[2U * i + 1U]);
        if (k_Hi < 0 || k_Lo < 0)
        {
            return std::nullopt;
        }
        out[i] = static_cast<unsigned char>((static_cast<unsigned>(k_Hi) << 4U) | static_cast<unsigned>(k_Lo));
    }
    return out;
}

auto ValidSidecarFilename(std::string_view name) -> bool
{
    if (name.empty() || name.size() > 128 || name == "." || name == "..")
    {
        return false;
    }
    for (const char k_C : name)
    {
        const auto k_U = static_cast<unsigned char>(k_C);
        if (k_U <= 0x20U || k_U >= 0x7FU || k_C == '/' || k_C == '\\' || k_C == ':')
        {
            return false;
        }
    }
    return true;
}
} // namespace

auto FormatDevDepsSidecar(const Digest& secret, std::string_view filename, const FileDigest& digest) -> std::string
{
    const std::string k_Body = "file " + std::string(filename) + "\nsize " + std::to_string(digest.m_Size) +
                               "\nproduct " + ToHex(digest.m_Digest) + '\n';
    return std::string(k_SidecarHeader) + "mac " + ToHex(SidecarMac(secret, k_Body)) + '\n' + k_Body;
}

auto FormatDevDepsSidecar(const Digest& secret, const std::vector<DevDepsSidecarEntry>& entries) -> std::string
{
    if (entries.empty())
    {
        return FormatDevDepsSidecarNone(secret);
    }
    std::string body;
    for (const auto& e : entries)
    {
        body += "file " + e.m_Filename + "\nsize " + std::to_string(e.m_Digest.m_Size) + "\nproduct " +
                ToHex(e.m_Digest.m_Digest) + '\n';
    }
    return std::string(k_SidecarHeader) + "mac " + ToHex(SidecarMac(secret, body)) + '\n' + body;
}

auto FormatDevDepsSidecarNone(const Digest& secret) -> std::string
{
    constexpr std::string_view k_Body = "none\n";
    return std::string(k_SidecarHeader) + "mac " + ToHex(SidecarMac(secret, k_Body)) + '\n' + std::string(k_Body);
}

auto ParseDevDepsSidecar(const Digest& secret, std::string_view bytes) -> std::optional<DevDepsSidecar>
{
    if (bytes.size() > k_SidecarMaxBytes || !bytes.starts_with(k_SidecarHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_SidecarHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    constexpr std::size_t k_HexLen = k_HashSize * 2U;
    if (bytes.size() < k_MacTag.size() + k_HexLen + 1U || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexLen] != '\n')
    {
        return std::nullopt;
    }
    const auto k_RecordedMac = ParseSidecarHex64(bytes.substr(k_MacTag.size(), k_HexLen));
    if (!k_RecordedMac)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexLen + 1U);
    if (!DigestEqual(*k_RecordedMac, SidecarMac(secret, bytes)))
    {
        return std::nullopt;
    }
    if (bytes == "none\n")
    {
        return DevDepsSidecar{false, {}, {}, {}};
    }
    auto const k_NextLine = [&]() -> std::optional<std::string_view>
    {
        const auto k_Nl = bytes.find('\n');
        if (k_Nl == std::string_view::npos)
        {
            return std::nullopt;
        }
        const std::string_view k_Line = bytes.substr(0, k_Nl);
        bytes.remove_prefix(k_Nl + 1U);
        return k_Line;
    };
    std::vector<DevDepsSidecarEntry> entries;
    while (!bytes.empty())
    {
        const auto k_L1 = k_NextLine();
        const auto k_L2 = k_NextLine();
        const auto k_L3 = k_NextLine();
        if (!k_L1 || !k_L2 || !k_L3)
        {
            return std::nullopt;
        }
        if (!k_L1->starts_with("file ") || !k_L2->starts_with("size ") || !k_L3->starts_with("product "))
        {
            return std::nullopt;
        }
        const std::string_view k_Fname = k_L1->substr(5);
        const std::string_view k_SzText = k_L2->substr(5);
        const std::string_view k_ProdText = k_L3->substr(8);
        if (!ValidSidecarFilename(k_Fname) || k_SzText.empty() || k_SzText.size() > 20 ||
            (k_SzText.size() > 1 && k_SzText[0] == '0'))
        {
            return std::nullopt;
        }
        std::uint64_t size = 0;
        const auto [k_Ptr, k_Ec] = std::from_chars(k_SzText.data(), k_SzText.data() + k_SzText.size(), size);
        if (k_Ec != std::errc{} || k_Ptr != k_SzText.data() + k_SzText.size() || size == 0 ||
            size > k_SidecarMaxRuntimeBytes)
        {
            return std::nullopt;
        }
        const auto k_Prod = ParseSidecarHex64(k_ProdText);
        if (!k_Prod)
        {
            return std::nullopt;
        }
        entries.push_back(DevDepsSidecarEntry{std::string(k_Fname), FileDigest{*k_Prod, size}});
    }
    if (entries.empty())
    {
        return std::nullopt;
    }
    DevDepsSidecar out{true, std::move(entries[0].m_Filename), entries[0].m_Digest, {}};
    if (entries.size() > 1U)
    {
        out.m_ExtraEntries.assign(std::make_move_iterator(entries.begin() + 1), std::make_move_iterator(entries.end()));
    }
    return out;
}

auto ResolveBackendKey(std::string_view backend, const std::string& option, std::string_view debug, bool sanitized,
                       std::string_view library, const TargetDescription& target, bool emitLlvm) -> std::string
{
    if (backend == "llvm" || option != "-O0" || (debug != "none" && debug != "lines") || sanitized || emitLlvm)
    {
        return "llvm";
    }
    if (std::string_view(target.m_Arch) != "x86_64")
    {
        return "llvm";
    }
    const std::string_view k_Os(target.m_Os);
    if (k_Os != "windows" && k_Os != "linux")
    {
        return "llvm";
    }
    if (library == "shared" || library == "reloadable")
    {
        return "llvm";
    }
    return "fast";
}

auto IncrementalDisabledByEnvironment() -> bool
{
    const auto k_Value = TryAgniEnv("NO_INCREMENTAL").value_or(std::nullopt).value_or("");
    return !k_Value.empty() && k_Value != "0";
}

auto NoopAllowed(const NoopRequest& request) -> bool
{
    // Fault-injected builds never use the store (D41), nor this; neither does a build that
    // will fail for a missing LLVM / linker (reported by the slow path), nor one whose compiler
    // cannot be identified. Instance recheck is default-on inside partition() via `.iver` verdict
    // cache; explicit `AGNI_INTERNAL_RECHECK_INSTANCES` `"1"` / `"fault"` forces partition/recheck
    // and disables whole-build noop hits.
    const auto k_EnvNonEmpty = [](const char* name)
    {
        const auto k_Val = TryEnvironmentValue(name).value_or(std::nullopt);
        return k_Val.has_value() && !k_Val->empty();
    };
    const auto k_EnvIsOne = [](const char* name)
    {
        const auto k_Val = TryEnvironmentValue(name).value_or(std::nullopt);
        return k_Val.has_value() && *k_Val == "1";
    };
    const bool k_OptInspectionEnv =
        k_EnvNonEmpty("AGNI_INTERNAL_OPT_REPORT") || k_EnvNonEmpty("AGNI_INTERNAL_EMIT_ASM") ||
        k_EnvNonEmpty("AGNI_INTERNAL_EMIT_OPT_IR") || k_EnvIsOne("AGNI_INTERNAL_EXPLAIN_INLINING") ||
        k_EnvIsOne("AGNI_INTERNAL_EXPLAIN_VECTORIZATION");
    const auto k_Recheck = TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES").value_or(std::nullopt).value_or("");
    return !TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT").value_or(std::nullopt) && k_Recheck != "1" &&
           k_Recheck != "fault" && !TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT_CGU").value_or(std::nullopt) &&
           !TryEnvironmentValue("AGNI_INTERNAL_CACHE_FAULT").value_or(std::nullopt) && !k_OptInspectionEnv &&
           !IncrementalDisabledByEnvironment() && !request.m_Toolchain.m_LlvmMissing &&
           !request.m_Toolchain.m_LinkerMissing && !request.m_Toolchain.m_Compiler.empty();
}

namespace
{
constexpr std::string_view k_HeaderDigestHeader = "agni-header-digest 1\n";
constexpr std::string_view k_HeaderDigestMacDomain = "agni-header-digest-mac-1\n";
constexpr size_t k_HeaderDigestMaxBytes = 65536;

auto ParseDigestHex64(std::string_view hex) -> std::optional<Digest>
{
    if (hex.size() != 64)
    {
        return std::nullopt;
    }
    const auto k_Nibble = [](char ch) -> int
    {
        if (ch >= '0' && ch <= '9')
        {
            return ch - '0';
        }
        if (ch >= 'a' && ch <= 'f')
        {
            return 10 + (ch - 'a');
        }
        return -1;
    };
    Digest out{};
    for (size_t i = 0; i < out.size(); ++i)
    {
        const int k_Hi = k_Nibble(hex[i * 2]);
        const int k_Lo = k_Nibble(hex[i * 2 + 1]);
        if (k_Hi < 0 || k_Lo < 0)
        {
            return std::nullopt;
        }
        out[i] = static_cast<unsigned char>((static_cast<unsigned>(k_Hi) << 4U) | static_cast<unsigned>(k_Lo));
    }
    return out;
}

auto VerifyHeaderDigestRecord(const Digest& secret, const Fs::path& slotDir, const std::string& headerPath) -> bool
{
    if (!TryRequireNoLinks(slotDir, Fs::path("header-digest"), "header digest record"))
    {
        return false;
    }
    const auto k_Read = ReadBounded(slotDir / "header-digest", k_HeaderDigestMaxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return false;
    }
    std::string_view bytes = k_Read.m_Text;
    if (!bytes.starts_with(k_HeaderDigestHeader))
    {
        return false;
    }
    bytes.remove_prefix(k_HeaderDigestHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + 64 + 1 || !bytes.starts_with(k_MacTag) || bytes[k_MacTag.size() + 64] != '\n')
    {
        return false;
    }
    const auto k_Mac = ParseDigestHex64(bytes.substr(k_MacTag.size(), 64));
    if (!k_Mac)
    {
        return false;
    }
    bytes.remove_prefix(k_MacTag.size() + 64 + 1);
    Hasher macHasher(secret);
    macHasher.Update(k_HeaderDigestMacDomain).Update(bytes);
    if (!DigestEqual(*k_Mac, macHasher.GetDigest()))
    {
        return false;
    }
    const auto k_NextLine = [&](std::string_view& line) -> bool
    {
        const size_t k_Nl = bytes.find('\n');
        if (k_Nl == std::string_view::npos)
        {
            return false;
        }
        line = bytes.substr(0, k_Nl);
        bytes.remove_prefix(k_Nl + 1);
        return true;
    };
    std::string_view line;
    if (!k_NextLine(line) || !line.starts_with("size "))
    {
        return false;
    }
    line.remove_prefix(5);
    uint64_t expectedSize = 0;
    const auto [k_SizePtr, k_SizeEc] = std::from_chars(line.data(), line.data() + line.size(), expectedSize);
    if (k_SizeEc != std::errc{} || k_SizePtr != line.data() + line.size())
    {
        return false;
    }
    if (!k_NextLine(line) || !line.starts_with("digest "))
    {
        return false;
    }
    line.remove_prefix(7);
    const auto k_ExpectedDigest = ParseDigestHex64(line);
    if (!k_ExpectedDigest)
    {
        return false;
    }
    if (!bytes.starts_with("path "))
    {
        return false;
    }
    bytes.remove_prefix(5);
    const size_t k_Colon = bytes.find(':');
    if (k_Colon == std::string_view::npos)
    {
        return false;
    }
    size_t pathLen = 0;
    const std::string_view k_LenText = bytes.substr(0, k_Colon);
    const auto [k_LenPtr, k_LenEc] = std::from_chars(k_LenText.data(), k_LenText.data() + k_LenText.size(), pathLen);
    if (k_LenEc != std::errc{} || k_LenPtr != k_LenText.data() + k_LenText.size())
    {
        return false;
    }
    bytes.remove_prefix(k_Colon + 1);
    if (pathLen >= bytes.size() || bytes[pathLen] != '\n')
    {
        return false;
    }
    const std::string_view k_RecordedPath = bytes.substr(0, pathLen);
    bytes.remove_prefix(pathLen + 1);
    if (k_RecordedPath != headerPath)
    {
        return false;
    }
    if (!k_NextLine(line) || line != "end" || !bytes.empty())
    {
        return false;
    }
    // Read and digest the header directly so same-length edits (even with
    // preserved timestamps) never pass as a no-op hit.
    const auto k_Actual = FileProductDigest(secret, headerPath, expectedSize);
    return k_Actual && k_Actual->m_Size == expectedSize && DigestEqual(k_Actual->m_Digest, *k_ExpectedDigest);
}

auto InputFileSizeLimit(std::string_view path) -> uint64_t
{
    if (path.ends_with(".agni") || path.ends_with(".THIRD_PARTY_NOTICES.txt"))
    {
        return SourceSizeLimit();
    }
    if (path.ends_with(".a") || path.ends_with(".lib"))
    {
        return k_ObjectSizeLimit;
    }
    if (path.ends_with(".dll") || path.ends_with(".so"))
    {
        return std::max<uint64_t>(k_ObjectSizeLimit, uint64_t{256} << 20U);
    }
    return std::min<uint64_t>(k_ObjectSizeLimit, std::max<uint64_t>(SourceSizeLimit(), EmbedSizeLimit()));
}

auto Check(const NoopRequest& request, Timings& timings, std::optional<Digest>& secretValue,
           std::optional<BoundedRead>& entryRead, std::string* explain) -> std::optional<NoopHit>
{
    auto note = [&](std::string_view message)
    {
        if (explain)
        {
            *explain += "[cache] ";
            *explain += message;
            *explain += '\n';
        }
    };
    auto loadedSecret = LoadOrCreateCacheSecret();
    if (!loadedSecret)
    {
        note("noop check failed: " + loadedSecret.error());
        return std::nullopt;
    }
    secretValue = *loadedSecret;
    const auto& secret = *secretValue;
    const auto k_RequestSlot = CacheSlot(request.m_SourcePath, request.m_RequestedOutput, request.m_Option,
                                         request.m_Trace, request.m_Sanitize, request.m_Lto);
    if (const auto k_LinksOk = TryCheckCacheLinks(request.m_CacheRoot, k_RequestSlot); !k_LinksOk)
    {
        note("noop check failed: " + k_LinksOk.error());
        return std::nullopt;
    }
    const auto k_ManifestPath = TryNoopManifestFile(request);
    if (!k_ManifestPath)
    {
        note("noop check failed: cannot resolve input manifest path");
        return std::nullopt;
    }
    const auto k_Recorded = ReadInputManifest(secret, *k_ManifestPath, InputManifestSizeBound());
    if (!k_Recorded)
    {
        std::error_code ec;
        note(Fs::exists(*k_ManifestPath, ec) && !ec ? "input manifest unreadable or invalid" : "no input manifest");
        return std::nullopt;
    }
    std::error_code statEc;
    const auto k_StatIndexPath = Fs::absolute(request.m_CacheRoot / "stat-index.v1", statEc);
    if (statEc)
    {
        note("noop check failed: cannot resolve stat index path: " + statEc.message());
        return std::nullopt;
    }
    StatIndex statIndex(secret, k_StatIndexPath, StatIndexBypassed());
    struct SaveStatIndex
    {
        const StatIndex& m_Index;
        ~SaveStatIndex()
        {
            m_Index.Save();
        }
    } const k_SaveStatIndex{statIndex};
    std::error_code contextEc;
    const auto k_ContextFields = BuildNoopContextFields(request, &statIndex, &contextEc);
    if (!k_ContextFields)
    {
        note("noop check failed: cannot resolve build context paths");
        return std::nullopt;
    }
    if (!DigestEqual(k_Recorded->m_Context, InputContext(secret, *k_ContextFields)))
    {
        note("request context changed");
        return std::nullopt;
    }
    const Fs::path k_RecordedOutput(k_Recorded->m_Output);
    if (request.m_RequestedOutput.empty())
    {
        // The default output (named after the entry module, whose bytes are checked below):
        // refuse a planted link as the slow path does.
        if (const auto k_BuildOk = TryRequireNoLinks({}, Fs::path(".agni") / "build", "build output directory");
            !k_BuildOk)
        {
            note("noop check failed: " + k_BuildOk.error());
            return std::nullopt;
        }
    }
    else if (k_RecordedOutput != request.m_RequestedOutput)
    {
        note("requested output changed: " + k_RecordedOutput.string() + " -> " + request.m_RequestedOutput.string());
        return std::nullopt;
    }
    // Inputs: validate entry source via clean stat-index lookup when available (zero re-hash),
    // otherwise read_bounded once and seed stat-index when outside the racily-clean window.
    const auto& first = k_Recorded->m_Files.front();
    uint64_t entryStreamed = 0;
    bool entryMatched = false;
    std::optional<FileStatMeta> entryStatBefore;
    if (first.m_Path == request.m_SourcePath)
    {
        if (const auto k_CachedEntry =
                statIndex.CachedProductDigest(request.m_SourcePath, SourceSizeLimit(), &entryStatBefore))
        {
            if (k_CachedEntry->m_Size == first.m_Size && DigestEqual(k_CachedEntry->m_Digest, first.m_Digest))
            {
                entryMatched = true;
            }
        }
    }
    if (!entryMatched)
    {
        entryRead = ReadBounded(request.m_SourcePath, SourceSizeLimit());
        if (entryRead->m_Status != BoundedRead::Status::Ok || first.m_Path != request.m_SourcePath ||
            first.m_Size != entryRead->m_Text.size() ||
            !DigestEqual(first.m_Digest, ProductDigest(secret, entryRead->m_Text)))
        {
            note("source/vendor file changed or exceeded limit: " + request.m_SourcePath);
            return std::nullopt;
        }
        entryStreamed = entryRead->m_Text.size();
        statIndex.SeedIfClean(request.m_SourcePath, entryStatBefore, entryRead->m_Text, first.m_Digest);
    }
    // The other sources and the probes are independent reads: checked on the worker pool (-j),
    // stopping at the first difference (100k: ~1400 probes, ~200 files).
    const size_t k_OtherFiles = k_Recorded->m_Files.size() - 1;
    const size_t k_Items = k_OtherFiles + k_Recorded->m_Probes.size();
    std::atomic<bool> unchanged{true};
    std::atomic<uint64_t> otherBytesStreamed{0};
    std::mutex explainMu;
    size_t firstMismatch = k_Items;
    std::string mismatchReason;
    RunPool(request.m_Jobs ? std::min(request.m_Jobs, k_Items) : DefaultWorkers(k_Items), k_Items,
            [&](size_t item)
            {
                bool equal = false;
                if (item < k_OtherFiles)
                {
                    const auto& file = k_Recorded->m_Files[item + 1];
                    uint64_t fileStreamed = 0;
                    const auto k_Now =
                        statIndex.ProductDigestOf(file.m_Path, InputFileSizeLimit(file.m_Path), nullptr, &fileStreamed);
                    if (fileStreamed > 0)
                    {
                        otherBytesStreamed.fetch_add(fileStreamed, std::memory_order_relaxed);
                    }
                    equal = k_Now && k_Now->m_Size == file.m_Size && DigestEqual(k_Now->m_Digest, file.m_Digest);
                    if (!equal && explain)
                    {
                        const std::lock_guard<std::mutex> k_Lock(explainMu);
                        if (item < firstMismatch)
                        {
                            firstMismatch = item;
                            mismatchReason = "source/vendor file changed or exceeded limit: " + file.m_Path;
                        }
                    }
                }
                else
                {
                    const auto& probe = k_Recorded->m_Probes[item - k_OtherFiles];
                    equal = EvaluateProbe(probe) == probe.m_Result;
                    if (!equal && explain)
                    {
                        const std::lock_guard<std::mutex> k_Lock(explainMu);
                        if (item < firstMismatch)
                        {
                            firstMismatch = item;
                            mismatchReason = "probe changed: " + probe.m_Path;
                        }
                    }
                }
                if (!equal)
                {
                    unchanged = false;
                }
                return equal;
            });
    if (!unchanged)
    {
        if (explain)
        {
            note(mismatchReason.empty() ? "input check failed" : mismatchReason);
        }
        return std::nullopt;
    }
    // The destinations this build would refuse (the slow path reports them). A recorded source
    // is unchanged (checked above), so it can be the timings file only when their sizes match:
    // same_path (several file-system calls) runs for those alone, not per recorded file.
    auto const k_CheckSidePath = [&](const Fs::path& dest, std::string_view label) -> bool
    {
        if (dest.empty())
        {
            return true;
        }
        if (!request.m_SourcePlanPath.empty() && SamePath(dest, request.m_SourcePlanPath))
        {
            note(std::string(label) + " path conflicts with build input or output: " + dest.string());
            return false;
        }
        if (request.m_SourcePlan)
        {
            for (const auto& [k_Id, k_Package] : request.m_SourcePlan->m_Packages)
            {
                (void)k_Id;
                if (!k_Package.m_Entry.empty() && SamePath(dest, k_Package.m_Entry))
                {
                    note(std::string(label) + " path conflicts with build input or output: " + dest.string());
                    return false;
                }
            }
        }
        std::error_code absent;
        const auto k_DestSize = Fs::file_size(dest, absent);
        if (!absent)
        {
            for (const auto& file : k_Recorded->m_Files)
            {
                if (file.m_Size == k_DestSize && SamePath(dest, file.m_Path))
                {
                    note(std::string(label) + " path conflicts with build input or output: " + dest.string());
                    return false;
                }
            }
        }
        else
        {
            std::error_code existsEc;
            if (Fs::exists(dest, existsEc) || existsEc)
            {
                // Not a regular file (a directory, a broken link, or unreadable): let the slow path
                // decide.
                note(std::string(label) + " path is not a regular file: " + dest.string());
                return false;
            }
        }
        if (SamePath(k_RecordedOutput, dest))
        {
            note(std::string(label) + " path conflicts with build input or output: " + dest.string());
            return false;
        }
        return true;
    };
    std::vector<std::pair<Fs::path, std::string_view>> sidePaths;
    if (!request.m_TimingsPath.empty())
    {
        sidePaths.emplace_back(request.m_TimingsPath, "timings");
        const auto k_DetailEnv = TryEnvironmentValue("AGNI_INTERNAL_TIMINGS_DETAIL");
        if (k_DetailEnv && *k_DetailEnv && **k_DetailEnv == "1")
        {
            Fs::path detailPath = request.m_TimingsPath;
            detailPath += ".detail.json";
            sidePaths.emplace_back(std::move(detailPath), "timings detail");
        }
    }
    if (!request.m_EmitDepsPath.empty())
    {
        sidePaths.emplace_back(request.m_EmitDepsPath, "emit-deps");
    }
    if (!request.m_Header.empty())
    {
        sidePaths.emplace_back(Fs::path(request.m_Header), "emit-header");
    }
    for (std::size_t i = 0; i < sidePaths.size(); ++i)
    {
        if (!k_CheckSidePath(sidePaths[i].first, sidePaths[i].second))
        {
            return std::nullopt;
        }
        for (std::size_t j = 0; j < i; ++j)
        {
            if (SamePath(sidePaths[i].first, sidePaths[j].first))
            {
                note(std::string(sidePaths[i].second) + " path conflicts with " + std::string(sidePaths[j].second) +
                     ": " + sidePaths[i].first.string());
                return std::nullopt;
            }
        }
    }
    // Products, under the output lock: the executable and the CGU manifest it was linked under
    // are the ones this manifest vouches for.
    auto outputLock = FileLock::TryAcquire(k_RecordedOutput.parent_path() /
                                           ("." + k_RecordedOutput.filename().string() + ".agni-lock"));
    if (!outputLock)
    {
        note("noop check failed: " + outputLock.error());
        return std::nullopt;
    }
    const auto k_Executable = statIndex.ProductDigestOf(k_RecordedOutput, UINT64_MAX);
    if (!k_Executable || !DigestEqual(k_Executable->m_Digest, k_Recorded->m_Executable))
    {
        note("output binary modified/missing: " + k_RecordedOutput.string());
        return std::nullopt;
    }
    if (LibraryProductsMissing(*request.m_Target, request.m_Library, request.m_Header, request.m_Debug,
                               k_RecordedOutput) ||
        SanitizerRuntimeMissing(*request.m_Target, request.m_Sanitize, k_RecordedOutput))
    {
        note("output side product missing for: " + k_RecordedOutput.string());
        return std::nullopt;
    }
    const auto k_SlotNow = CacheSlot(request.m_SourcePath, k_RecordedOutput, request.m_Option, request.m_Trace,
                                     request.m_Sanitize, request.m_Lto);
    if (const auto k_LinksOk = TryCheckCacheLinks(request.m_CacheRoot, k_SlotNow); !k_LinksOk)
    {
        note("noop check failed: " + k_LinksOk.error());
        return std::nullopt;
    }
    if (!request.m_Header.empty())
    {
        std::error_code slotEc;
        const Fs::path k_SlotDir = Fs::absolute(request.m_CacheRoot / k_SlotNow, slotEc);
        if (slotEc || !VerifyHeaderDigestRecord(secret, k_SlotDir, request.m_Header))
        {
            note("output header content mismatch or missing digest record: " + request.m_Header);
            return std::nullopt;
        }
    }
    std::error_code manifestEc;
    const Fs::path k_CguManifestPath = Fs::absolute(request.m_CacheRoot / k_SlotNow / "manifest", manifestEc);
    if (manifestEc)
    {
        note("noop check failed: cannot resolve cgu manifest path: " + manifestEc.message());
        return std::nullopt;
    }
    const auto k_CguManifestDigest =
        statIndex.ProductDigestOf(k_CguManifestPath, ManifestSizeBound(ManifestReadEntries(k_Recorded->m_CguCount)));
    if (!k_CguManifestDigest || !DigestEqual(k_CguManifestDigest->m_Digest, k_Recorded->m_CguManifest))
    {
        note("cgu manifest mismatch");
        return std::nullopt;
    }
    // A hit is never an --emit-llvm build (D59): IR an earlier one left describes another build.
    std::error_code staleIr;
    const auto k_IrPath = Fs::absolute(request.m_CacheRoot / k_SlotNow / "ir", staleIr);
    if (!staleIr)
    {
        Fs::remove_all(k_IrPath, staleIr);
    }
    // Count only source/vendor bytes actually streamed for BLAKE3 validation (stat-index hits
    // read 0 source bytes).
    timings.m_Counters.m_BytesHashed += entryStreamed + otherBytesStreamed.load(std::memory_order_relaxed);
    timings.m_Counters.m_CgusReused += k_Recorded->m_CguCount;
    timings.m_Hit = true;
    note("noop manifest hit (" + std::to_string(k_Recorded->m_Files.size()) + " inputs verified)");
    if (explain)
    {
        *explain += timings.m_Counters.ExplainObjects();
    }
    std::vector<std::string> depInputs;
    depInputs.reserve(k_Recorded->m_Files.size() + request.m_LinkArchives.size() + 2);
    const std::string k_NoticesFile =
        (k_RecordedOutput.parent_path() / (k_RecordedOutput.filename().string() + ".THIRD_PARTY_NOTICES.txt")).string();
    for (const auto& file : k_Recorded->m_Files)
    {
        if (file.m_Path != k_NoticesFile)
        {
            depInputs.push_back(file.m_Path);
        }
    }
    if (!request.m_SourcePlanPath.empty())
    {
        std::error_code planEc;
        const auto k_PlanAbs = Fs::absolute(request.m_SourcePlanPath, planEc);
        if (planEc)
        {
            note("noop check failed: cannot resolve source plan path: " + planEc.message());
            return std::nullopt;
        }
        depInputs.push_back(k_PlanAbs.lexically_normal().string());
    }
    for (const auto& archive : request.m_LinkArchives)
    {
        depInputs.push_back(archive);
    }
    return NoopHit{k_RecordedOutput, k_Recorded->m_CguCount, std::move(depInputs)};
}
} // namespace

namespace
{
auto EscapeDepfilePath(std::string_view path, bool isTarget) -> std::string
{
    std::string out;
    out.reserve(path.size() + 8);
    size_t backslashes = 0;
    auto const k_FlushBs = [&](size_t mult)
    {
        for (size_t k = 0; k < backslashes * mult; ++k)
        {
            out.push_back('\\');
        }
        backslashes = 0;
    };
    for (size_t i = 0; i < path.size(); ++i)
    {
        const char k_C = path[i];
        if (k_C == '\\')
        {
            ++backslashes;
            continue;
        }
        if (k_C == ' ' || k_C == '\t' || k_C == '#')
        {
            k_FlushBs(2);
            out.push_back('\\');
            out.push_back(k_C);
        }
        else if (k_C == ':' && isTarget)
        {
            const bool k_WinDrive = (i == 1 && backslashes == 0 &&
                                     ((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z')) &&
                                     i + 1 < path.size() && (path[i + 1] == '/' || path[i + 1] == '\\'));
            if (k_WinDrive)
            {
                k_FlushBs(1);
                out.push_back(':');
            }
            else
            {
                k_FlushBs(2);
                out.push_back('\\');
                out.push_back(':');
            }
        }
        else if (k_C == '$')
        {
            k_FlushBs(1);
            out.append("$$");
        }
        else
        {
            k_FlushBs(1);
            out.push_back(k_C);
        }
    }
    k_FlushBs(2);
    return out;
}
} // namespace

auto FormatDepfile(std::string_view target, const std::vector<std::string>& deps) -> std::string
{
    std::string out = EscapeDepfilePath(target, true);
    out.push_back(':');
    std::vector<std::string_view> seen;
    seen.reserve(deps.size());
    for (const auto& dep : deps)
    {
        if (dep.empty() || std::find(seen.begin(), seen.end(), dep) != seen.end())
        {
            continue;
        }
        seen.push_back(dep);
        out.append(" \\\n  ");
        out.append(EscapeDepfilePath(dep, false));
    }
    out.push_back('\n');
    return out;
}

auto CheckNoop(const NoopRequest& request, Timings& timings, std::optional<Digest>& secret,
               std::optional<BoundedRead>& entryRead, std::string* explain) -> std::optional<NoopHit>
{
    return timings.Measure("input_manifest",
                           [&]() -> std::optional<NoopHit>
                           {
                               return Check(request, timings, secret, entryRead, explain);
                           });
}

auto NoopHitReport(const NoopRequest& request, bool json, const std::string& target, const Fs::path& output,
                   DiagnosticVersion version) -> std::pair<std::string, std::string>
{
    // D42: nothing ran, nothing is rewritten (metadata.json untouched, LLVM never loaded);
    // every check passed when the manifest was written and its inputs are equal.
    std::map<std::string, std::string> checks;
    for (const auto* name : {"syntax", "types", "ownership", "code_generation", "link"})
    {
        checks[name] = "passed";
    }
    const Source k_Source{request.m_SourcePath, "", {}};
    std::ostringstream out;
    std::ostringstream err;
    k_Source.Report(json, checks, "build", target, out, err, false, version);
    if (!json)
    {
        out << "Built " << output.string() << " (cache hit)\n";
    }
    return {out.str(), err.str()};
}
} // namespace Agni
