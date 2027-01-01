#include "driver/SummaryPlan.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "backend/IrFailure.hpp"
#include "cache/BuildDemand.hpp"
#include "cache/FnReusePlan.hpp"
#include "cache/FnSummary.hpp"
#include "cache/KeyFile.hpp"
#include "cache/ObjectStore.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/StdlibSummaries.hpp"
#include "cache/Summary.hpp"
#include "cache/SummaryFiles.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SummaryReach.hpp"
#include "daemon/MetadataCache.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/FileExport.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/IrFaultPlan.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/SnapshotPlan.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "support/Fingerprint.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
constexpr std::string_view k_FnSummaryNamespace = "fn-summary-1";
constexpr std::string_view k_FnSummaryFilename = "fn-summaries";
constexpr std::string_view k_BuildDemandNamespace = "build-demand-1";
constexpr std::string_view k_BuildDemandFilename = "build-demand.v1";
constexpr std::string_view k_BuildFnSummaryFilename = "build-fn-summaries";

auto AbsolutePath(const Fs::path& path) -> Fs::path
{
    std::error_code ec;
    const auto k_Abs = Fs::absolute(path, ec);
    return ec ? path : k_Abs;
}

auto FnReuseModeName(FnReuseMode mode) -> std::string
{
    switch (mode)
    {
    case FnReuseMode::Off:
        return "off";
    case FnReuseMode::Observe:
        return "observe";
    case FnReuseMode::Verify:
        return "verify";
    case FnReuseMode::Use:
        return "use";
    }
    return "off";
}

auto EnvFieldValue(const char* name) -> std::string
{
    return TryEnvironmentValue(name).value_or(std::nullopt).value_or("\x01unset");
}

auto FnReuseDebugDisabled() -> bool
{
    const auto k_Recheck = TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES").value_or(std::nullopt).value_or("");
    const auto k_VerifyInc =
        TryEnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL").value_or(std::nullopt).value_or("");
    const auto k_SparseFault =
        TryEnvironmentValue("AGNI_INTERNAL_BORROW_SPARSE_FAULT").value_or(std::nullopt).value_or("");
    const auto k_PrefetchFault =
        TryEnvironmentValue("AGNI_INTERNAL_PREFETCH_FAULT").value_or(std::nullopt).value_or("");
    const auto k_Crosscheck =
        TryEnvironmentValue("AGNI_INTERNAL_SPARSE_CROSSCHECK").value_or(std::nullopt).value_or("");
    const auto k_Liveness = TryEnvironmentValue("AGNI_INTERNAL_LIVENESS_WORK").value_or(std::nullopt).value_or("");
    const auto k_CloseCheck = TryEnvironmentValue("AGNI_INTERNAL_CLOSE_CHECK").value_or(std::nullopt).value_or("");
    const auto k_TypeScan = TryEnvironmentValue("AGNI_INTERNAL_TYPE_SCAN").value_or(std::nullopt).value_or("");
    return TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS").value_or(std::nullopt).has_value() ||
           TryEnvironmentValue("AGNI_INTERNAL_BORROW_LOG").value_or(std::nullopt).has_value() ||
           !k_SparseFault.empty() || !k_PrefetchFault.empty() || k_Crosscheck == "1" || k_Liveness == "1" ||
           k_CloseCheck == "1" || k_TypeScan == "1" || k_VerifyInc == "1" ||
           TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT").value_or(std::nullopt).has_value() ||
           TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT_CGU").value_or(std::nullopt).has_value() ||
           TryEnvironmentValue("AGNI_INTERNAL_CACHE_FAULT").value_or(std::nullopt).has_value() || k_Recheck == "1" ||
           k_Recheck == "fault";
}

auto FnReuseEligible(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity)
    -> bool
{
    if (fileRequest.m_Command != "check" || fileRequest.m_NoIncremental || IncrementalDisabledByEnvironment() ||
        fileRequest.m_LintCheck || fileRequest.m_DocCheck || fileRequest.m_CheckConventions ||
        fileRequest.m_DocCommand || !fileRequest.m_LayoutPath.empty() || !fileRequest.m_PanicGate.m_Entries.empty() ||
        !fileRequest.m_PanicGate.m_AllowlistPath.empty() || !fileRequest.m_FileExport.m_Selector.empty() ||
        fileRequest.m_CacheRoot.empty() || FnReuseDebugDisabled())
    {
        return false;
    }
    if (!filePlan.m_Selected || !buildIdentity.m_Request.m_Target ||
        buildIdentity.m_Request.m_Toolchain.m_Compiler.empty())
    {
        return false;
    }
    return true;
}

auto ComputeFnSummarySlot(const FileRequest& fileRequest, const FilePlan& filePlan, const NoopRequest& noopRequest)
    -> Fs::path
{
    std::string key = "agni-fn-summary-slot-1\n";
    key += noopRequest.m_SourcePath;
    key += '\n';
    key += noopRequest.m_ModuleRoot.lexically_normal().string();
    key += '\n';
    if (noopRequest.m_Target)
    {
        key += noopRequest.m_Target->m_LlvmTriple;
    }
    key += "\nlang=";
    key += LanguageModeName(fileRequest.m_LanguageMode);
    key += "\ncond=";
    key += noopRequest.m_Conditions;
    key += "\ndeny_warnings=";
    key += fileRequest.m_DenyWarnings ? "1" : "0";
    key += "\nstrict=";
    key += fileRequest.m_StrictBuild ? "1" : "0";
    key += "\ntest_build=";
    key += fileRequest.m_TestBuild ? "1" : "0";
    key += "\nbench_build=";
    key += fileRequest.m_BenchBuild ? "1" : "0";
    key += "\nrelease=";
    key += fileRequest.m_Release ? "1" : "0";
    key += "\nopt_level=";
    key += std::to_string(fileRequest.m_OptLevel);
    if (!fileRequest.m_Profile.empty())
    {
        key += "\nprofile=";
        key += fileRequest.m_Profile;
    }
    if (!filePlan.m_TestModules.empty())
    {
        std::vector<std::string> sortedMods = filePlan.m_TestModules;
        std::sort(sortedMods.begin(), sortedMods.end());
        key += "\ntest_modules=";
        for (const auto& mod : sortedMods)
        {
            key += mod;
            key += ';';
        }
    }
    if (!fileRequest.m_TestFilter.empty())
    {
        key += "\ntest_filter=";
        key += fileRequest.m_TestFilter;
    }
    key += "\nunsafe=";
    key += noopRequest.m_UnsafeChecks;
    key += "\nscale=";
    key += std::to_string(noopRequest.m_BorrowWorkScale);
    key += "\ntarget_name=";
    key += fileRequest.m_Target;
    if (!fileRequest.m_StdRoot.empty())
    {
        key += "\nstd_root=";
        key += fileRequest.m_StdRoot.lexically_normal().string();
    }
    if (noopRequest.m_SourcePlan)
    {
        key += "\nplan=";
        key += noopRequest.m_SourcePlan->m_Identity;
    }
    return Fs::path(k_FnSummaryNamespace) / Fingerprint(key);
}

auto TryCheckFnSummaryLinks(const Fs::path& cacheRoot, const Fs::path& slot) -> std::expected<void, std::string>
{
    if (const auto k_SlotOk = TryCheckCacheLinks(cacheRoot, slot); !k_SlotOk)
    {
        return k_SlotOk;
    }
    auto root = cacheRoot.lexically_normal();
    if (!root.has_filename() && root.has_relative_path())
    {
        root = root.parent_path();
    }
    const Fs::path k_Leaf = slot / k_FnSummaryFilename;
    if (root.is_relative())
    {
        return TryRequireNoLinks({}, root / k_Leaf, "fn summary cache");
    }
    if (root.has_relative_path())
    {
        return TryRequireNoLinks(root.parent_path(), root.filename() / k_Leaf, "fn summary cache");
    }
    return TryRequireNoLinks(root, k_Leaf, "fn summary cache");
}

auto BuildFnReuseContextFields(const FileRequest& fileRequest, const BuildIdentity& buildIdentity)
    -> std::optional<std::vector<std::string>>
{
    if (!buildIdentity.m_Request.m_Target)
    {
        return std::nullopt;
    }
    NoopRequest noopReq = buildIdentity.m_Request;
    noopReq.m_DevSharedDeps = false;
    auto fields = TryNoopContextFields(noopReq, nullptr);
    if (!fields || fields->empty())
    {
        return std::nullopt;
    }
    fields->emplace_back("fn_reuse_namespace=fn-summary-1");
    fields->emplace_back("check_target_name=" + fileRequest.m_Target);
    fields->emplace_back("check_std_root=" + ShippedStdRoot().string());
    fields->emplace_back("check_std_root_flag=" + fileRequest.m_StdRoot.lexically_normal().string());
    for (const char* name : {"AGNI_INTERNAL_EMBED_DIR_LIMIT", "AGNI_INTERNAL_EMBED_DIR_MAX_FILES",
                             "AGNI_INTERNAL_BORROW_DENSE", "AGNI_INTERNAL_BORROW_SMALL", "AGNI_INTERNAL_BORROW_SHARE"})
    {
        fields->emplace_back(std::string(name) + "=" + EnvFieldValue(name));
    }
    const std::string k_PreviewPromises =
        TryAgniEnv("PREVIEW_CAPABILITY_PROMISES").value_or(std::nullopt).value_or("\x01unset");
    fields->emplace_back("check_lang=" + std::string(LanguageModeName(fileRequest.m_LanguageMode)));
    fields->emplace_back("check_deny_warnings=" + std::string(fileRequest.m_DenyWarnings ? "1" : "0"));
    fields->emplace_back("check_strict=" + std::string(fileRequest.m_StrictBuild ? "1" : "0"));
    fields->emplace_back("check_lint=" + std::string(fileRequest.m_LintCheck ? "1" : "0"));
    fields->emplace_back("check_doc=" + std::string(fileRequest.m_DocCheck ? "1" : "0"));
    fields->emplace_back("check_conventions=" + std::string(fileRequest.m_CheckConventions ? "1" : "0"));
    fields->emplace_back("check_doc_command=" + std::string(fileRequest.m_DocCommand ? "1" : "0"));
    fields->emplace_back("check_unsafe=" + noopReq.m_UnsafeChecks);
    fields->emplace_back("check_conditions=" + noopReq.m_Conditions);
    fields->emplace_back("check_borrow_work_scale=" + std::to_string(noopReq.m_BorrowWorkScale));
    fields->emplace_back("check_error_limit=" + std::to_string(ErrorLimit()));
    fields->emplace_back("check_preview_capability_promises=" + k_PreviewPromises);
    return fields;
}

auto BuildFnReuseEligible(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity)
    -> bool
{
    if ((fileRequest.m_Command != "build" && fileRequest.m_Command != "run") || filePlan.m_Optimize ||
        fileRequest.m_OptLevel != 0 || filePlan.m_Library || fileRequest.m_EmitObj || fileRequest.m_EmitLlvm ||
        fileRequest.WantsOptInspection() || filePlan.m_Fuzzer || !fileRequest.m_HeaderPath.empty() ||
        !fileRequest.m_LayoutPath.empty() || fileRequest.m_LintCheck || fileRequest.m_DocCheck ||
        fileRequest.m_CheckConventions || fileRequest.m_DocCommand || !fileRequest.m_PanicGate.m_Entries.empty() ||
        !fileRequest.m_PanicGate.m_AllowlistPath.empty() || !fileRequest.m_FileExport.m_Selector.empty() ||
        !fileRequest.m_TestModulesPath.empty() || fileRequest.m_NoIncremental || IncrementalDisabledByEnvironment() ||
        fileRequest.m_CacheRoot.empty() || FnReuseDebugDisabled())
    {
        return false;
    }
    if (!filePlan.m_Selected || !buildIdentity.m_Request.m_Target ||
        buildIdentity.m_Request.m_Toolchain.m_Compiler.empty())
    {
        return false;
    }
    return true;
}

auto ComputeBuildDemandSlot(const FileRequest& fileRequest, const FilePlan& filePlan, const NoopRequest& noopRequest)
    -> Fs::path
{
    std::string key = "agni-build-demand-slot-1\n";
    key += noopRequest.m_SourcePath;
    key += '\n';
    key += noopRequest.m_ModuleRoot.lexically_normal().string();
    key += '\n';
    if (noopRequest.m_Target)
    {
        key += noopRequest.m_Target->m_LlvmTriple;
    }
    key += "\nopt=" + filePlan.m_Option;
    key += "\ndebug=" + filePlan.m_DebugName;
    key += "\nbackend=" + filePlan.m_BackendKey;
    key += "\nsanitize=" + filePlan.m_SanitizeKey;
    key += "\nunsafe=" + filePlan.m_UnsafeChecksKey;
    key += "\nremap=" + filePlan.m_RemapText;
    key += "\ntest=" + std::string(fileRequest.m_TestBuild ? "1" : "0");
    key += "\nbench=" + std::string(fileRequest.m_BenchBuild ? "1" : "0");
    key += "\ncond=" + noopRequest.m_Conditions;
    if (!fileRequest.m_StdRoot.empty())
    {
        key += "\nstd_root=" + fileRequest.m_StdRoot.lexically_normal().string();
    }
    if (noopRequest.m_SourcePlan)
    {
        key += "\nplan=" + noopRequest.m_SourcePlan->m_Identity;
    }
    return Fs::path(k_BuildDemandNamespace) / Fingerprint(key);
}

auto TryCheckSlotLeafLinks(const Fs::path& cacheRoot, const Fs::path& slot, std::string_view leafName,
                           std::string_view label) -> std::expected<void, std::string>
{
    if (const auto k_SlotOk = TryCheckCacheLinks(cacheRoot, slot); !k_SlotOk)
    {
        return k_SlotOk;
    }
    auto root = cacheRoot.lexically_normal();
    if (!root.has_filename() && root.has_relative_path())
    {
        root = root.parent_path();
    }
    const Fs::path k_Leaf = slot / leafName;
    if (root.is_relative())
    {
        return TryRequireNoLinks({}, root / k_Leaf, label);
    }
    if (root.has_relative_path())
    {
        return TryRequireNoLinks(root.parent_path(), root.filename() / k_Leaf, label);
    }
    return TryRequireNoLinks(root, k_Leaf, label);
}

auto BuildDemandContextFields(const FileRequest& fileRequest, const FilePlan& filePlan,
                              const BuildIdentity& buildIdentity) -> std::optional<std::vector<std::string>>
{
    auto fields = BuildFnReuseContextFields(fileRequest, buildIdentity);
    if (!fields)
    {
        return std::nullopt;
    }
    fields->emplace_back("build_demand_namespace=build-demand-1");
    fields->emplace_back("build_compiler=" + buildIdentity.m_CompilerIdentity);
    fields->emplace_back("build_llvm=" + buildIdentity.m_LlvmIdentity);
    fields->emplace_back(std::string("build_triple=") + (filePlan.m_Triple ? filePlan.m_Triple : ""));
    fields->emplace_back("build_opt=" + std::string(filePlan.m_Option));
    fields->emplace_back("build_debug=" + std::string(filePlan.m_DebugName));
    fields->emplace_back("build_remap=" + std::string(filePlan.m_RemapText));
    fields->emplace_back("build_sanitize=" + std::string(filePlan.m_SanitizeKey));
    fields->emplace_back("build_unsafe=" + std::string(filePlan.m_UnsafeChecksKey));
    fields->emplace_back("build_backend=" + std::string(filePlan.m_BackendKey));
    fields->emplace_back("build_lto=" + std::string(filePlan.m_LtoKey));
    fields->emplace_back("build_test=" + std::string(fileRequest.m_TestBuild ? "1" : "0"));
    fields->emplace_back("build_bench=" + std::string(fileRequest.m_BenchBuild ? "1" : "0"));
    fields->emplace_back("build_test_filter=" + fileRequest.m_TestFilter);
    fields->emplace_back("build_trace_resources=" + std::string(fileRequest.m_TraceResources ? "1" : "0"));
    return fields;
}

void RecordBuildDemandStats(Timings& timings, const BuildDemandStats& stats)
{
    timings.m_BuildFnReuseMode = BuildFnReuseModeName(stats.m_Mode);
    timings.m_BuildFnReusePredictedSkips = stats.m_PredictedSkips;
    timings.m_BuildFnReuseAdoptedSkips = stats.m_AdoptedSkips;
    timings.m_BuildFnReuseObjectValidUnits = stats.m_ObjectValidUnits;
    timings.m_BuildFnReuseObjectValidCgus = stats.m_ObjectValidCgus;
    timings.m_BuildFnReuseDirtyUnits = stats.m_DirtyUnits;
    timings.m_BuildFnReuseMissingObjectUnits = stats.m_MissingObjectUnits;
    timings.m_BuildFnReuseObserveActualHits = stats.m_ObserveActualHits;
    timings.m_BuildFnReuseObserveOverpredicted = stats.m_ObserveOverpredicted;
    timings.m_BuildFnReuseObserveUnderpredicted = stats.m_ObserveUnderpredicted;
}

void RecordFnReuseStats(Timings& timings, const FnReuseStats& stats)
{
    timings.m_FnReuseMode = FnReuseModeName(stats.m_Mode);
    timings.m_FnReuseEligible = stats.m_Eligible;
    timings.m_FnReusePredictedHits = stats.m_PredictedHits;
    timings.m_FnReuseAdoptedHits = stats.m_AdoptedHits;
    timings.m_FnReuseBodyChanged = stats.m_BodyChanged;
    timings.m_FnReuseDepInvalidated = stats.m_DepInvalidated;
    timings.m_FnReuseSccInvalidated = stats.m_SccInvalidated;
    timings.m_FnReuseExcluded = stats.m_Excluded;
    timings.m_FnReuseMaterialized = stats.m_MaterializedForLowering;
}

auto ReceiverViewEqual(const ReceiverView& left, const ReceiverView& right) -> bool
{
    if (left.m_Active != right.m_Active || left.m_Entries.size() != right.m_Entries.size())
    {
        return false;
    }
    for (size_t i = 0; i < left.m_Entries.size(); ++i)
    {
        const auto& a = left.m_Entries[i];
        const auto& b = right.m_Entries[i];
        if (a.m_Exclusive != b.m_Exclusive || a.m_FieldNames != b.m_FieldNames || a.m_FieldIndices != b.m_FieldIndices)
        {
            return false;
        }
    }
    return true;
}

auto ReplacesParametersEqual(const Function& fn, const FnBodyRecord& rec) -> bool
{
    const std::vector<bool> k_Actual =
        fn.m_ReplacesParameters.empty() ? std::vector<bool>(fn.m_Parameters.size(), false) : fn.m_ReplacesParameters;
    const std::vector<bool> k_Expected =
        rec.m_ReplacesParameters.empty() ? std::vector<bool>(fn.m_Parameters.size(), false) : rec.m_ReplacesParameters;
    return k_Actual == k_Expected;
}
} // namespace

SummaryPlan::SummaryPlan(const Fs::path& cacheRoot, Fs::path slot)
    : k_RequestSlot(std::move(slot)), k_SummaryFile(AbsolutePath(cacheRoot / k_RequestSlot / "summaries")),
      k_SummarySizeFile(AbsolutePath(cacheRoot / k_RequestSlot / "summaries.size"))
{
}

auto SummaryPlan::Read(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                       const NoopProbe& inputProbe, SnapshotPlan& snapshots, Timings& timings, SummaryOptions options)
    -> std::expected<void, std::string>
{
    auto& summaries = m_Bodies;
    // P2 b4 (src/cache/summary.h): module summaries on builds that reach the CGU
    // store; every mode that reads checked bodies elsewhere (layout / lint / docs
    // / header / emit-obj / panic gate / borrow facts / O2's whole-program CGU)
    // runs without them. P2 a4b (D-P2.32): --release too, keeping the bodies O2
    // per-module CGUs copied checked.
    const auto k_SummariesEnv = TryEnvironmentValue("AGNI_INTERNAL_SUMMARIES");
    const bool k_SummariesDisabled = k_SummariesEnv && *k_SummariesEnv && **k_SummariesEnv == "off";
    if (!options.m_Warm && fileRequest.m_Command != "check" && (!filePlan.m_Optimize || GetO2Cgus() != O2Cgus::Whole) &&
        !fileRequest.m_EmitObj && !fileRequest.m_EmitLlvm && options.m_Fault == IrFault::None && !filePlan.m_Library &&
        fileRequest.m_HeaderPath.empty() && fileRequest.m_LayoutPath.empty() && !fileRequest.m_LintCheck &&
        !fileRequest.m_DocCheck && !fileRequest.m_CheckConventions && !fileRequest.m_DocCommand && !filePlan.m_Fuzzer &&
        fileRequest.m_PanicGate.m_Entries.empty() && fileRequest.m_PanicGate.m_AllowlistPath.empty() &&
        fileRequest.m_TestModulesPath.empty() &&
        [&]
        {
            const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
            return !k_Env || !*k_Env;
        }() &&
        !k_SummariesDisabled)
    {
        summaries.emplace();
        m_WriteModuleSummaries = true;
        summaries->m_Read = !options.m_Retry && !fileRequest.m_NoIncremental; // still recorded
        summaries->m_Trace = fileRequest.m_ExplainCache || !fileRequest.m_TimingsPath.empty();
        if (!summaries->m_Read)
        {
            summaries->m_Miss = options.m_Retry ? "stale_retry" : "bypassed";
            timings.RecordReason("summary_outcome", options.m_Retry ? "stale_retry" : "bypassed");
        }
        else
        {
            timings.RecordReason("summary_outcome", "eligible_read");
        }
        summaries->m_Context =
            buildIdentity.m_CompilerIdentity + "\n" + TargetDescriptionJson(*filePlan.m_Selected) +
            "\ncommand=" + fileRequest.m_Command + (fileRequest.m_TestBuild ? " test" : "") +
            (fileRequest.m_BenchBuild ? " bench" : "") + "\nconditions=" + BuildConditionsKey(filePlan.m_Build) +
            "\nsanitize=" + filePlan.m_SanitizeKey + "\nunsafe=" + filePlan.m_UnsafeChecksKey +
            "\nrelease=" + (filePlan.m_Optimize ? O2CgusName(GetO2Cgus()) : "0") +
            (fileRequest.m_OptLevel == 1 || fileRequest.m_OptLevel == 3 ? "\nopt=" + filePlan.m_Option
                                                                        : std::string()) +
            (filePlan.m_LtoKey.empty() ? std::string() : "\nlto=" + filePlan.m_LtoKey);
        // Every input-manifest context field too (borrow-work-scale, limits, stack
        // size): what can change a check's outcome must change the prediction.
        for (const auto& field : NoopContextFields(buildIdentity.m_Request))
        {
            summaries->m_Context += '\n' + std::to_string(field.size()) + ':' + field;
        }
        if (inputProbe.m_SecretValue)
        {
            summaries->m_Secret = *inputProbe.m_SecretValue;
        }
        else
        {
            auto loaded = LoadOrCreateCacheSecret();
            if (!loaded)
            {
                return std::unexpected(loaded.error());
            }
            summaries->m_Secret = *loaded;
        }
        summaries->m_StdContext = StdSummaryContext(fileRequest, filePlan, buildIdentity);
        snapshots.EnsureStdCache(fileRequest, summaries->m_Secret);
        snapshots.m_StdCtxKey = StdlibCache::SummaryContextKey(summaries->m_Secret, summaries->m_StdContext);
        // Slice 2: read before the load, so recorded body spans can skip lexing.
        if (summaries->m_Read)
        {
            std::expected<void, std::string> linksResult;
            timings.Measure(
                "summary_read",
                [&]
                {
                    linksResult = TryCheckCacheLinks(fileRequest.m_CacheRoot, k_RequestSlot);
                    if (!linksResult)
                    {
                        return;
                    }
                    if (auto cachedSum = DaemonLookupSummaryFile(k_SummaryFile, summaries->m_Secret))
                    {
                        summaries->m_Loaded = std::move(*cachedSum);
                    }
                    else if (auto file = ReadSummaries(summaries->m_Secret, k_SummaryFile, k_SummarySizeFile))
                    {
                        DaemonStoreSummaryFile(k_SummaryFile, summaries->m_Secret, *file);
                        summaries->m_Loaded = std::move(*file);
                    }
                    else if (summaries->m_Trace)
                    {
                        std::error_code ec;
                        summaries->m_Miss = !Fs::exists(k_SummaryFile, ec) && !ec ? "missing_file" : "invalid_file";
                    }
                    // When `std.agnimod` snapshot is active, leave `std_loaded` off so any
                    // unhydrated stdlib units check with complete bodies and publish a 100%
                    // self-contained snapshot (avoiding partial/skipped bodies in
                    // `std.agnimod`).
                    if (snapshots.m_StdCache && snapshots.m_StdCache->Enabled() && !snapshots.m_StdSnapshotWant)
                    {
                        if (auto stdSum = snapshots.m_StdCache->LoadSummaries(snapshots.m_StdCtxKey))
                        {
                            summaries->m_StdLoaded = std::move(*stdSum);
                        }
                    }
                });
            if (!linksResult)
            {
                return linksResult;
            }
        }
        summaries->Index();
    }
    else if (options.m_Warm)
    {
        timings.RecordReason("summary_outcome", "skipped_warm");
    }
    else if (fileRequest.m_Command == "check")
    {
        timings.RecordReason("summary_outcome", "skipped_check");
    }
    else if (k_SummariesDisabled)
    {
        timings.RecordReason("summary_outcome", "disabled");
    }
    else
    {
        timings.RecordReason("summary_outcome", "skipped_options");
    }
    return {};
}
auto SummaryPlan::Publish(const FileRequest& fileRequest, SnapshotPlan& snapshots, Timings& timings,
                          const SummaryProducts& products) -> std::expected<void, std::string>
{
    // P2 b4: this build's summaries (every unit no plain body tainted), beside
    // the input manifest's slot; unchanged bytes are left alone.
    if (!m_Bodies || !m_WriteModuleSummaries)
    {
        return {};
    }
    auto& summaries = m_Bodies;
    std::expected<void, std::string> result;
    timings.Measure(
        "summary_write",
        [&]
        {
            if (const auto k_LinksOk = TryCheckCacheLinks(fileRequest.m_CacheRoot, k_RequestSlot); !k_LinksOk)
            {
                result = k_LinksOk;
                return;
            }
            // a4b: what this build's O2 CGUs copied (built or recorded) stays checked.
            const auto k_Copied = CollectSummaryCopies(products.m_Program, products.m_Cgus, products.m_Callees);
            const auto k_CollectedSum = CollectSummaries(products.m_Program, products.m_UnitInputs, &k_Copied);
            if (summaries->m_Trace)
            {
                auto report = summaries->Report(products.m_Program, fileRequest.m_ExplainCache);
                timings.m_Counters.m_UnitsTainted = report.m_UnitsTainted;
                timings.m_Counters.m_FnsTainted = report.m_FnsTainted;
                timings.m_SummaryJson = std::move(report.m_Json);
                if (fileRequest.m_ExplainCache)
                {
                    const Progress::Hold k_Quiet;
                    std::cerr << report.m_Explanation;
                }
            }
            const auto k_Text = FormatSummaries(summaries->m_Secret, k_CollectedSum);
            const auto k_Current = ReadBounded(k_SummaryFile, k_Text.size() + 1);
            if (k_Current.m_Status != BoundedRead::Status::Ok || k_Current.m_Text != k_Text)
            {
                std::error_code ec;
                Fs::create_directories(k_SummaryFile.parent_path(), ec);
                if (auto wr = TryReplaceFileContents(k_SummaryFile, k_Text); !wr)
                {
                    result = std::unexpected(wr.error());
                    return;
                }
            }
            DaemonStoreSummaryFile(k_SummaryFile, summaries->m_Secret, k_CollectedSum);
            // The size sidecar bounds the next build's pre-load read (cache/summary.h).
            const auto k_SizeText = FormatSummarySize(summaries->m_Secret, k_Text.size());
            const auto k_Sized = ReadBounded(k_SummarySizeFile, k_SizeText.size() + 1);
            if (k_Sized.m_Status != BoundedRead::Status::Ok || k_Sized.m_Text != k_SizeText)
            {
                if (auto wr = TryReplaceFileContents(k_SummarySizeFile, k_SizeText); !wr)
                {
                    result = std::unexpected(wr.error());
                    return;
                }
            }
            const auto k_ReachText =
                FormatSummaryReach(summaries->m_Secret, products.m_Program, *summaries, products.m_SummaryReach);
            const auto k_Reached = ReadBounded(products.m_SummaryReachFile, k_ReachText.size() + 1);
            if (k_Reached.m_Status != BoundedRead::Status::Ok || k_Reached.m_Text != k_ReachText)
            {
                if (auto wr = TryReplaceFileContents(products.m_SummaryReachFile, k_ReachText); !wr)
                {
                    result = std::unexpected(wr.error());
                    return;
                }
            }
            if (auto parsedReach = ParseSummaryReach(summaries->m_Secret, k_ReachText, k_ReachText.size() + 1))
            {
                DaemonStoreSummaryReach(products.m_SummaryReachFile, summaries->m_Secret, *parsedReach);
            }
            if (products.m_UseStore && snapshots.m_StdCache && snapshots.m_StdCache->Enabled())
            {
                const auto k_FreshStdSum =
                    CollectStdSummaries(products.m_Program, products.m_Cgus, products.m_UnitInputs, &k_Copied);
                if (!k_FreshStdSum.m_Units.empty())
                {
                    const auto k_FreshStdReach = CollectStdSummaryReach(products.m_Program, *summaries,
                                                                        products.m_SummaryReach, products.m_StdReach);
                    snapshots.m_StdCache->PublishSummaries(snapshots.m_StdCtxKey, k_FreshStdSum, k_FreshStdReach);
                }
            }
        });
    return result;
}

auto SummaryPlan::PrepareFnReuse(const FileRequest& fileRequest, const FilePlan& filePlan,
                                 const BuildIdentity& buildIdentity, const NoopProbe& inputProbe, Program& program,
                                 Timings& timings, bool warmReused, bool retry, bool syntaxFailed, IrFault fault)
    -> std::expected<void, std::string>
{
    const BuildFnReuseMode k_BuildMode = ParseBuildFnReuseMode();
    timings.m_BuildFnReuseMode = BuildFnReuseModeName(k_BuildMode);
    if (fileRequest.m_Command != "check")
    {
        if (k_BuildMode == BuildFnReuseMode::Off || warmReused || retry || syntaxFailed || fault != IrFault::None ||
            !BuildFnReuseEligible(fileRequest, filePlan, buildIdentity))
        {
            return {};
        }
        if (inputProbe.m_SecretValue)
        {
            m_FnReuseSecret = *inputProbe.m_SecretValue;
        }
        else
        {
            auto loaded = LoadOrCreateCacheSecret();
            if (!loaded)
            {
                return std::unexpected(loaded.error());
            }
            m_FnReuseSecret = *loaded;
        }
        const auto k_ContextFields = BuildDemandContextFields(fileRequest, filePlan, buildIdentity);
        if (!k_ContextFields)
        {
            return {};
        }
        m_BuildFnReuseMode = k_BuildMode;
        m_FnReuseContextDigest = FnContextDigest(m_FnReuseSecret, *k_ContextFields);
        m_BuildDemandSlot = ComputeBuildDemandSlot(fileRequest, filePlan, buildIdentity.m_Request);
        m_BuildDemandFile = AbsolutePath(fileRequest.m_CacheRoot / m_BuildDemandSlot / k_BuildDemandFilename);
        m_BuildFnSummaryFile = AbsolutePath(fileRequest.m_CacheRoot / m_BuildDemandSlot / k_BuildFnSummaryFilename);
        if (const auto k_LinksOk = TryCheckSlotLeafLinks(fileRequest.m_CacheRoot, m_BuildDemandSlot,
                                                         k_BuildDemandFilename, "build demand cache");
            !k_LinksOk)
        {
            return k_LinksOk;
        }
        if (const auto k_LinksOk = TryCheckSlotLeafLinks(fileRequest.m_CacheRoot, m_BuildDemandSlot,
                                                         k_BuildFnSummaryFilename, "build fn summary cache");
            !k_LinksOk)
        {
            return k_LinksOk;
        }
        m_LoadedBuildDemand = ReadBuildDemand(m_FnReuseSecret, m_BuildDemandFile, k_BuildDemandMaxBytes);
        m_LoadedFnSummaries = ReadFnSummaries(m_FnReuseSecret, m_BuildFnSummaryFile, FnSummarySizeBound());

        if (!m_Bodies)
        {
            m_Bodies.emplace();
            m_Bodies->m_Secret = m_FnReuseSecret;
            m_Bodies->m_Read = false;
            m_Bodies->m_CapturePerFn = true;
            m_Bodies->Begin(program);
            program.m_BodySummaries = &*m_Bodies;
        }
        else
        {
            m_Bodies->m_CapturePerFn = true;
            program.m_BodySummaries = &*m_Bodies;
        }

        const FnReuseMode k_InnerMode = k_BuildMode == BuildFnReuseMode::Use      ? FnReuseMode::Use
                                        : k_BuildMode == BuildFnReuseMode::Verify ? FnReuseMode::Verify
                                                                                  : FnReuseMode::Observe;
        m_FnReusePlan = PlanFunctionReuse(program, m_FnReuseSecret, m_FnReuseContextDigest,
                                          m_LoadedFnSummaries ? &*m_LoadedFnSummaries : nullptr, k_InnerMode, false);
        const ObjectStore k_ObjStore(AbsolutePath(fileRequest.m_CacheRoot / "objects"), m_FnReuseSecret);
        m_BuildDemandPlan = PlanBuildDemandReuse(program, m_FnReuseSecret, m_FnReuseContextDigest,
                                                 m_LoadedBuildDemand ? &*m_LoadedBuildDemand : nullptr, *m_FnReusePlan,
                                                 k_ObjStore, k_BuildMode);
        for (const auto& dec : m_BuildDemandPlan->m_Decisions)
        {
            if (dec.m_BodyRequired && !dec.m_Reason.empty())
            {
                timings.RecordReason("build_fn_reuse_miss", dec.m_Reason);
            }
        }
        if (k_BuildMode == BuildFnReuseMode::Use)
        {
            for (const auto& dec : m_BuildDemandPlan->m_Decisions)
            {
                if (!dec.m_ObjectValid || dec.m_BodyRequired || dec.m_FnRecord == nullptr)
                {
                    continue;
                }
                if (dec.m_UnitIndex >= program.m_Units.size() || !program.m_Units[dec.m_UnitIndex])
                {
                    continue;
                }
                auto& functions = program.m_Units[dec.m_UnitIndex]->m_Module.m_Functions;
                if (dec.m_FnIndex >= functions.size())
                {
                    continue;
                }
                auto& fn = functions[dec.m_FnIndex];
                if (fn.m_SummarySkipped)
                {
                    continue;
                }
                const auto& rec = *dec.m_FnRecord;
                if (!rec.m_ReplacesParameters.empty() && rec.m_ReplacesParameters.size() != fn.m_Parameters.size())
                {
                    continue;
                }
                fn.m_FnSummarySkipped = true;
                fn.m_SummarySkipped = true;
                fn.m_ReplacesParameters = rec.m_ReplacesParameters;
                if (fn.m_ReplacesParameters.empty())
                {
                    fn.m_ReplacesParameters.assign(fn.m_Parameters.size(), false);
                }
                fn.m_ReplacementSpans.assign(fn.m_Parameters.size(), Span{});
                fn.m_ReplacementCalls.clear();
                fn.m_InferredReceiverView = rec.m_InferredReceiverView;
                ++m_BuildDemandPlan->m_Stats.m_AdoptedSkips;
            }
        }
        RecordFnReuseStats(timings, m_FnReusePlan->m_Stats);
        RecordBuildDemandStats(timings, m_BuildDemandPlan->m_Stats);
        return {};
    }
    const FnReuseMode k_Mode = ParseFnReuseMode(fileRequest.m_Command == "check");
    timings.m_FnReuseMode = FnReuseModeName(k_Mode);
    if (k_Mode == FnReuseMode::Off || warmReused || retry || syntaxFailed || fault != IrFault::None ||
        !FnReuseEligible(fileRequest, filePlan, buildIdentity))
    {
        return {};
    }
    if (inputProbe.m_SecretValue)
    {
        m_FnReuseSecret = *inputProbe.m_SecretValue;
    }
    else
    {
        auto loaded = LoadOrCreateCacheSecret();
        if (!loaded)
        {
            return std::unexpected(loaded.error());
        }
        m_FnReuseSecret = *loaded;
    }
    const auto k_ContextFields = BuildFnReuseContextFields(fileRequest, buildIdentity);
    if (!k_ContextFields)
    {
        return {};
    }
    m_FnReuseMode = k_Mode;
    m_FnReuseContextDigest = FnContextDigest(m_FnReuseSecret, *k_ContextFields);
    m_FnSummarySlot = ComputeFnSummarySlot(fileRequest, filePlan, buildIdentity.m_Request);
    m_FnSummaryFile = AbsolutePath(fileRequest.m_CacheRoot / m_FnSummarySlot / k_FnSummaryFilename);
    if (const auto k_LinksOk = TryCheckFnSummaryLinks(fileRequest.m_CacheRoot, m_FnSummarySlot); !k_LinksOk)
    {
        return k_LinksOk;
    }
    m_LoadedFnSummaries = ReadFnSummaries(m_FnReuseSecret, m_FnSummaryFile, FnSummarySizeBound());

    m_Bodies.emplace();
    m_Bodies->m_Secret = m_FnReuseSecret;
    m_Bodies->m_Read = false;
    m_Bodies->m_CapturePerFn = true;
    m_Bodies->Begin(program);
    program.m_BodySummaries = &*m_Bodies;

    m_FnReusePlan = PlanFunctionReuse(program, m_FnReuseSecret, m_FnReuseContextDigest,
                                      m_LoadedFnSummaries ? &*m_LoadedFnSummaries : nullptr, m_FnReuseMode, false);
    for (const auto& decision : m_FnReusePlan->m_Decisions)
    {
        if (!decision.m_Reusable && !decision.m_Reason.empty())
        {
            timings.RecordReason("fn_reuse_miss", decision.m_Reason);
        }
    }

    if (m_FnReuseMode == FnReuseMode::Use)
    {
        struct SkippedBackup
        {
            size_t m_UnitIndex = 0;
            size_t m_FnIndex = 0;
            std::vector<bool> m_ReplacesParameters;
            std::vector<Span> m_ReplacementSpans;
            std::vector<ReplacementCall> m_ReplacementCalls;
            ReceiverView m_InferredReceiverView;
        };
        std::vector<size_t> deferredIndices;
        for (size_t i = 0; i < m_FnReusePlan->m_Decisions.size(); ++i)
        {
            const auto& decision = m_FnReusePlan->m_Decisions[i];
            if (!decision.m_Reusable || !decision.m_Record)
            {
                continue;
            }
            if (decision.m_UnitIndex >= program.m_Units.size() || !program.m_Units[decision.m_UnitIndex])
            {
                continue;
            }
            auto& functions = program.m_Units[decision.m_UnitIndex]->m_Module.m_Functions;
            if (decision.m_FnIndex >= functions.size())
            {
                continue;
            }
            auto& fn = functions[decision.m_FnIndex];
            const auto& rec = *decision.m_Record;
            if (!rec.m_ReplacesParameters.empty() && rec.m_ReplacesParameters.size() != fn.m_Parameters.size())
            {
                continue;
            }
            if (!rec.m_Effects.empty())
            {
                deferredIndices.push_back(i);
                continue;
            }
            fn.m_FnSummarySkipped = true;
            fn.m_SummarySkipped = true;
            fn.m_ReplacesParameters = rec.m_ReplacesParameters;
            if (fn.m_ReplacesParameters.empty())
            {
                fn.m_ReplacesParameters.assign(fn.m_Parameters.size(), false);
            }
            fn.m_ReplacementSpans.assign(fn.m_Parameters.size(), Span{});
            fn.m_ReplacementCalls.clear();
            fn.m_InferredReceiverView = rec.m_InferredReceiverView;
            ++m_FnReusePlan->m_Stats.m_AdoptedHits;
        }
        if (!deferredIndices.empty())
        {
            m_Bodies->m_AdoptDeferredFnReuse = [this, &program, &timings, deferred = std::move(deferredIndices)]()
            {
                if (!m_Bodies || !m_Bodies->m_ReplayEffect || !m_FnReusePlan)
                {
                    return;
                }
                std::vector<SkippedBackup> applied;
                applied.reserve(deferred.size());
                bool replayFailed = false;
                for (const size_t k_Idx : deferred)
                {
                    const auto& decision = m_FnReusePlan->m_Decisions[k_Idx];
                    if (!decision.m_Reusable || !decision.m_Record || decision.m_UnitIndex >= program.m_Units.size() ||
                        !program.m_Units[decision.m_UnitIndex])
                    {
                        continue;
                    }
                    auto& functions = program.m_Units[decision.m_UnitIndex]->m_Module.m_Functions;
                    if (decision.m_FnIndex >= functions.size())
                    {
                        continue;
                    }
                    auto& fn = functions[decision.m_FnIndex];
                    const auto& rec = *decision.m_Record;
                    if (!rec.m_ReplacesParameters.empty() && rec.m_ReplacesParameters.size() != fn.m_Parameters.size())
                    {
                        continue;
                    }
                    const size_t k_PrevCurrent = m_Bodies->m_Current;
                    m_Bodies->m_Current = decision.m_UnitIndex;
                    const bool k_PrevReplay = m_Bodies->m_ReplayingEffects;
                    m_Bodies->m_ReplayingEffects = true;
                    bool ok = true;
                    for (const auto& fx : rec.m_Effects)
                    {
                        if (!ValidateRecordedEffect(fx) || !m_Bodies->m_ReplayEffect(fx))
                        {
                            ok = false;
                            break;
                        }
                    }
                    m_Bodies->m_ReplayingEffects = k_PrevReplay;
                    m_Bodies->m_Current = k_PrevCurrent;
                    if (!ok)
                    {
                        replayFailed = true;
                        break;
                    }
                    applied.push_back({decision.m_UnitIndex, decision.m_FnIndex, fn.m_ReplacesParameters,
                                       fn.m_ReplacementSpans, fn.m_ReplacementCalls, fn.m_InferredReceiverView});
                    fn.m_FnSummarySkipped = true;
                    fn.m_SummarySkipped = true;
                    fn.m_ReplacesParameters = rec.m_ReplacesParameters;
                    if (fn.m_ReplacesParameters.empty())
                    {
                        fn.m_ReplacesParameters.assign(fn.m_Parameters.size(), false);
                    }
                    fn.m_ReplacementSpans.assign(fn.m_Parameters.size(), Span{});
                    fn.m_ReplacementCalls.clear();
                    fn.m_InferredReceiverView = rec.m_InferredReceiverView;
                    ++m_FnReusePlan->m_Stats.m_AdoptedHits;
                }
                if (replayFailed)
                {
                    for (auto& backup : applied)
                    {
                        auto& fn = program.m_Units[backup.m_UnitIndex]->m_Module.m_Functions[backup.m_FnIndex];
                        fn.m_FnSummarySkipped = false;
                        fn.m_SummarySkipped = false;
                        fn.m_ReplacesParameters = std::move(backup.m_ReplacesParameters);
                        fn.m_ReplacementSpans = std::move(backup.m_ReplacementSpans);
                        fn.m_ReplacementCalls = std::move(backup.m_ReplacementCalls);
                        fn.m_InferredReceiverView = std::move(backup.m_InferredReceiverView);
                    }
                    m_FnReusePlan->m_Stats.m_AdoptedHits -= applied.size();
                    for (auto& calls : m_Bodies->m_ReplayedInstanceCalls)
                    {
                        calls.clear();
                    }
                    m_Bodies->m_ReplayedFnInstanceCalls.clear();
                    m_Bodies->m_Stale = true;
                }
                timings.m_FnReuseAdoptedHits = m_FnReusePlan->m_Stats.m_AdoptedHits;
            };
        }
    }

    RecordFnReuseStats(timings, m_FnReusePlan->m_Stats);
    return {};
}

auto SummaryPlan::VerifyFnReuse(const Program& program, Source& source) const -> bool
{
    if (m_BuildFnReuseMode == BuildFnReuseMode::Verify && m_BuildDemandPlan)
    {
        for (const auto& dec : m_BuildDemandPlan->m_Decisions)
        {
            if (!dec.m_ObjectValid || dec.m_BodyRequired || dec.m_FnRecord == nullptr)
            {
                continue;
            }
            if (dec.m_UnitIndex >= program.m_Units.size() || !program.m_Units[dec.m_UnitIndex])
            {
                RecordFailure(source,
                              Diagnostic{"E9000", "build fn reuse verify mismatch", {0, 0}, source.Locate({0, 0})});
                return false;
            }
            const auto& unit = *program.m_Units[dec.m_UnitIndex];
            if (!unit.m_Source || dec.m_FnIndex >= unit.m_Module.m_Functions.size())
            {
                RecordFailure(source,
                              Diagnostic{"E9000", "build fn reuse verify mismatch", {0, 0}, source.Locate({0, 0})});
                return false;
            }
            const auto& fn = unit.m_Module.m_Functions[dec.m_FnIndex];
            const auto k_InFnSpan = [&](const Span& sp) -> bool
            {
                if (fn.m_Span.m_End <= fn.m_Span.m_Start)
                {
                    return true;
                }
                return sp.m_Start >= fn.m_Span.m_Start && sp.m_Start < fn.m_Span.m_End;
            };
            const bool k_HasFnDiag = std::ranges::any_of(unit.m_Source->m_Diagnostics,
                                                         [&](const Diagnostic& d)
                                                         {
                                                             return k_InFnSpan(d.m_Span);
                                                         }) ||
                                     std::ranges::any_of(unit.m_Source->m_Warnings,
                                                         [&](const Diagnostic& w)
                                                         {
                                                             return k_InFnSpan(w.m_Span);
                                                         });
            const bool k_BorrowMismatch =
                program.m_BorrowsChecked &&
                (!ReplacesParametersEqual(fn, *dec.m_FnRecord) ||
                 !ReceiverViewEqual(fn.m_InferredReceiverView, dec.m_FnRecord->m_InferredReceiverView));
            if (k_HasFnDiag || ComputeFnStableId(unit, fn) != dec.m_StableId || k_BorrowMismatch)
            {
                RecordFailure(source, Diagnostic{"E9000", "build fn reuse verify mismatch: " + dec.m_StableId,
                                                 fn.m_Span, unit.m_Source->Locate(fn.m_Span)});
                return false;
            }
        }
        return true;
    }
    if (m_FnReuseMode != FnReuseMode::Verify || !m_FnReusePlan)
    {
        return true;
    }
    for (const auto& decision : m_FnReusePlan->m_Decisions)
    {
        if (!decision.m_Reusable || !decision.m_Record)
        {
            continue;
        }
        if (decision.m_UnitIndex >= program.m_Units.size() || !program.m_Units[decision.m_UnitIndex])
        {
            RecordFailure(source, Diagnostic{"E9000", "fn reuse verify mismatch", {0, 0}, source.Locate({0, 0})});
            return false;
        }
        const auto& unit = *program.m_Units[decision.m_UnitIndex];
        if (!unit.m_Source || decision.m_FnIndex >= unit.m_Module.m_Functions.size())
        {
            RecordFailure(source, Diagnostic{"E9000", "fn reuse verify mismatch", {0, 0}, source.Locate({0, 0})});
            return false;
        }
        const auto& fn = unit.m_Module.m_Functions[decision.m_FnIndex];
        const auto k_InFnSpan = [&](const Span& sp) -> bool
        {
            if (fn.m_Span.m_End <= fn.m_Span.m_Start)
            {
                return true;
            }
            return sp.m_Start >= fn.m_Span.m_Start && sp.m_Start < fn.m_Span.m_End;
        };
        const bool k_HasFnDiag = std::ranges::any_of(unit.m_Source->m_Diagnostics,
                                                     [&](const Diagnostic& d)
                                                     {
                                                         return k_InFnSpan(d.m_Span);
                                                     }) ||
                                 std::ranges::any_of(unit.m_Source->m_Warnings,
                                                     [&](const Diagnostic& w)
                                                     {
                                                         return k_InFnSpan(w.m_Span);
                                                     });
        const bool k_BorrowMismatch =
            program.m_BorrowsChecked &&
            (!ReplacesParametersEqual(fn, *decision.m_Record) ||
             !ReceiverViewEqual(fn.m_InferredReceiverView, decision.m_Record->m_InferredReceiverView));
        if (k_HasFnDiag || ComputeFnStableId(unit, fn) != decision.m_StableId ||
            decision.m_Record->m_StableId != decision.m_StableId || k_BorrowMismatch)
        {
            RecordFailure(source, Diagnostic{"E9000", "fn reuse verify mismatch: " + decision.m_StableId, fn.m_Span,
                                             unit.m_Source->Locate(fn.m_Span)});
            return false;
        }
    }
    return true;
}

auto SummaryPlan::ObserveOrVerifyBuildReuse(const FileRequest& fileRequest, const Program& program,
                                            const Partition& cgus, const CguArtifacts& artifacts, Source& source,
                                            Timings& timings) -> bool
{
    if (m_BuildFnReuseMode == BuildFnReuseMode::Off || !m_BuildDemandPlan)
    {
        return true;
    }
    std::vector<bool> unitActuallyReused(program.m_Units.size(), true);
    std::vector<bool> unitHasCgu(program.m_Units.size(), false);
    for (size_t i = 0; i < cgus.m_Cgus.size() && i < artifacts.m_Reused.size(); ++i)
    {
        const auto& cgu = cgus.m_Cgus[i];
        if (!cgu.m_WholeProgram && !cgu.m_Instances && cgu.m_Unit < program.m_Units.size())
        {
            unitHasCgu[cgu.m_Unit] = true;
            if (!artifacts.m_Reused[i])
            {
                unitActuallyReused[cgu.m_Unit] = false;
            }
        }
    }
    uint64_t actualHits = 0;
    uint64_t overpredicted = 0;
    uint64_t underpredicted = 0;
    for (const auto& dec : m_BuildDemandPlan->m_Decisions)
    {
        if (dec.m_UnitIndex >= program.m_Units.size())
        {
            continue;
        }
        const bool k_UnitReused = unitHasCgu[dec.m_UnitIndex] && unitActuallyReused[dec.m_UnitIndex];
        const bool k_PredictedSkip = dec.m_ObjectValid && !dec.m_BodyRequired;
        if (k_PredictedSkip && k_UnitReused)
        {
            ++actualHits;
        }
        else if (k_PredictedSkip && !k_UnitReused)
        {
            ++overpredicted;
            if (m_BuildFnReuseMode == BuildFnReuseMode::Verify)
            {
                RecordFailure(source, Diagnostic{"E9000",
                                                 "build fn reuse verify mismatch: predicted reusable leaf " +
                                                     dec.m_StableId + " belonged to a rebuilt CGU",
                                                 {0, 0},
                                                 source.Locate({0, 0})});
                return false;
            }
        }
        else if (!k_PredictedSkip && k_UnitReused && dec.m_FnRecord != nullptr &&
                 dec.m_Reason == "missing_or_corrupt_object")
        {
            ++underpredicted;
        }
    }
    m_BuildDemandPlan->m_Stats.m_ObserveActualHits = actualHits;
    m_BuildDemandPlan->m_Stats.m_ObserveOverpredicted = overpredicted;
    m_BuildDemandPlan->m_Stats.m_ObserveUnderpredicted = underpredicted;
    RecordBuildDemandStats(timings, m_BuildDemandPlan->m_Stats);
    if (fileRequest.m_ExplainCache)
    {
        const Progress::Hold k_Quiet;
        std::cerr << "[build-fn-reuse] mode=" << BuildFnReuseModeName(m_BuildFnReuseMode)
                  << " predicted_skips=" << m_BuildDemandPlan->m_Stats.m_PredictedSkips
                  << " adopted_skips=" << m_BuildDemandPlan->m_Stats.m_AdoptedSkips
                  << " actual_object_hits=" << actualHits << " overpredicted=" << overpredicted << '\n';
    }
    return true;
}

auto SummaryPlan::PublishBuildReuse(const FileRequest& fileRequest, const Program& program, const Partition& cgus,
                                    const CguArtifacts& artifacts, const Source& source, Timings& timings)
    -> std::expected<void, std::string>
{
    if (m_BuildFnReuseMode == BuildFnReuseMode::Off || m_BuildDemandFile.empty() || m_BuildFnSummaryFile.empty() ||
        !source.m_Diagnostics.empty() || !source.m_Warnings.empty())
    {
        return {};
    }
    for (const auto& unit : program.m_Units)
    {
        if (!unit || !unit->m_Source || !unit->m_Source->m_Diagnostics.empty() || !unit->m_Source->m_Warnings.empty())
        {
            return {};
        }
    }
    std::expected<void, std::string> res;
    timings.Measure(
        "build_demand_write",
        [&]
        {
            if (const auto k_LinksOk = TryCheckSlotLeafLinks(fileRequest.m_CacheRoot, m_BuildDemandSlot,
                                                             k_BuildDemandFilename, "build demand cache");
                !k_LinksOk)
            {
                res = k_LinksOk;
                return;
            }
            if (const auto k_LinksOk = TryCheckSlotLeafLinks(fileRequest.m_CacheRoot, m_BuildDemandSlot,
                                                             k_BuildFnSummaryFilename, "build fn summary cache");
                !k_LinksOk)
            {
                res = k_LinksOk;
                return;
            }
            const auto k_FnSummaries = CollectFunctionSummaries(program, m_FnReuseSecret, m_FnReuseContextDigest,
                                                                m_FnReusePlan ? &*m_FnReusePlan : nullptr,
                                                                m_LoadedFnSummaries ? &*m_LoadedFnSummaries : nullptr);
            const auto k_FnFormatted = FormatFnSummaries(m_FnReuseSecret, k_FnSummaries, FnSummarySizeBound());
            const auto k_Demand = CollectBuildDemandRecord(
                program, cgus, artifacts.m_Keys, artifacts.m_Digests, artifacts.m_Sizes, artifacts.m_Callees,
                m_FnReuseSecret, m_FnReuseContextDigest, m_FnReusePlan ? &*m_FnReusePlan : nullptr);
            const auto k_DemandFormatted = FormatBuildDemand(m_FnReuseSecret, k_Demand, k_BuildDemandMaxBytes);
            if (!k_FnFormatted || !k_DemandFormatted)
            {
                return;
            }
            std::error_code dirEc;
            Fs::create_directories(m_BuildDemandFile.parent_path(), dirEc);
            if (dirEc)
            {
                res = std::unexpected("cannot create build demand cache directory: " + dirEc.message());
                return;
            }
            const auto k_CurFn = ReadBounded(m_BuildFnSummaryFile, k_FnFormatted->size() + 1);
            if (k_CurFn.m_Status != BoundedRead::Status::Ok || k_CurFn.m_Text != *k_FnFormatted)
            {
                if (auto wr = TryReplaceFileContents(m_BuildFnSummaryFile, *k_FnFormatted); !wr)
                {
                    res = std::unexpected(wr.error());
                    return;
                }
            }
            const auto k_CurDemand = ReadBounded(m_BuildDemandFile, k_DemandFormatted->size() + 1);
            if (k_CurDemand.m_Status != BoundedRead::Status::Ok || k_CurDemand.m_Text != *k_DemandFormatted)
            {
                if (auto wr = TryReplaceFileContents(m_BuildDemandFile, *k_DemandFormatted); !wr)
                {
                    res = std::unexpected(wr.error());
                    return;
                }
            }
        });
    return res;
}

auto PublishFnSummaries(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                        const Program& program, const Source& source, const BodySummaries* summaries,
                        const Timings& timings, const FnReusePlan* appliedPlan) -> bool
{
    (void)timings;
    const FnReuseMode k_Mode = ParseFnReuseMode(fileRequest.m_Command == "check");
    if (k_Mode == FnReuseMode::Off || !source.m_Diagnostics.empty() || !source.m_Warnings.empty() ||
        IrFaultPlan{}.Mode() != IrFault::None || !FnReuseEligible(fileRequest, filePlan, buildIdentity) || !summaries ||
        !summaries->m_CapturePerFn)
    {
        return false;
    }
    for (const auto& unit : program.m_Units)
    {
        if (!unit || !unit->m_Source || !unit->m_Source->m_Diagnostics.empty() || !unit->m_Source->m_Warnings.empty())
        {
            return false;
        }
    }
    Digest secret = summaries->m_Secret;
    if (secret == Digest{})
    {
        auto loaded = LoadOrCreateCacheSecret();
        if (!loaded)
        {
            return false;
        }
        secret = *loaded;
    }
    const auto k_ContextFields = BuildFnReuseContextFields(fileRequest, buildIdentity);
    if (!k_ContextFields)
    {
        return false;
    }
    const Digest k_ContextDigest = FnContextDigest(secret, *k_ContextFields);
    const Fs::path k_Slot = ComputeFnSummarySlot(fileRequest, filePlan, buildIdentity.m_Request);
    if (!TryCheckFnSummaryLinks(fileRequest.m_CacheRoot, k_Slot))
    {
        return false;
    }
    const Fs::path k_File = AbsolutePath(fileRequest.m_CacheRoot / k_Slot / k_FnSummaryFilename);
    const auto k_Previous = ReadFnSummaries(secret, k_File, FnSummarySizeBound());
    const auto k_Collected =
        CollectFunctionSummaries(program, secret, k_ContextDigest, appliedPlan, k_Previous ? &*k_Previous : nullptr);
    const auto k_Formatted = FormatFnSummaries(secret, k_Collected, FnSummarySizeBound());
    if (!k_Formatted)
    {
        return false;
    }
    const auto k_Current = ReadBounded(k_File, k_Formatted->size() + 1);
    if (k_Current.m_Status == BoundedRead::Status::Ok && k_Current.m_Text == *k_Formatted)
    {
        return true;
    }
    std::error_code dirEc;
    Fs::create_directories(k_File.parent_path(), dirEc);
    if (dirEc)
    {
        return false;
    }
    return TryReplaceFileContents(k_File, *k_Formatted).has_value();
}
} // namespace Agni
