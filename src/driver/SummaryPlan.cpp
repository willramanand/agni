#include "driver/SummaryPlan.hpp"

#include <expected>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>

#include "backend/IrFailure.hpp"
#include "cache/KeyFile.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/StdlibSummaries.hpp"
#include "cache/Summary.hpp"
#include "cache/SummaryFiles.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SummaryReach.hpp"
#include "daemon/MetadataCache.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/SnapshotPlan.hpp"
#include "model/BodySummaries.hpp"
#include "Noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
auto AbsolutePath(const Fs::path& path) -> Fs::path
{
    std::error_code ec;
    const auto k_Abs = Fs::absolute(path, ec);
    return ec ? path : k_Abs;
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
    if (!m_Bodies)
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
} // namespace Agni
