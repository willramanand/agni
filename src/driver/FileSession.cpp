#include "driver/FileSession.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "analysis/Recheck.hpp"
#include "base/concurrency/SchedulerTrace.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "ffi/CHeader.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Manifest.hpp"
#include "cache/Products.hpp"
#include "cache/StdlibCache.hpp"
#include "cli/Runner.hpp"
#include "cli/TargetDoctor.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/ArtifactPublication.hpp"
#include "driver/ArtifactValidation.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/BuildMetadata.hpp"
#include "driver/CacheState.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/CheckCache.hpp"
#include "driver/CheckedActions.hpp"
#include "driver/Dependencies.hpp"
#include "driver/EmitBatch.hpp"
#include "driver/EmitUnit.hpp"
#include "driver/FileCheck.hpp"
#include "driver/FileExport.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/IdentityRecord.hpp"
#include "driver/InputPublication.hpp"
#include "driver/IrFaultPlan.hpp"
#include "driver/LinkDemands.hpp"
#include "driver/LinkInputs.hpp"
#include "driver/LinkPublication.hpp"
#include "driver/LinkRuntime.hpp"
#include "driver/LinkStaging.hpp"
#include "driver/ModuleLoad.hpp"
#include "driver/NativeCommand.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/ObjectBuild.hpp"
#include "driver/OutputGuard.hpp"
#include "driver/OutputPlan.hpp"
#include "driver/PartitionInputs.hpp"
#include "driver/SharedDependencies.hpp"
#include "driver/SnapshotPlan.hpp"
#include "driver/SummaryPlan.hpp"
#include "driver/SummaryRetry.hpp"
#include "driver/WarmRecheck.hpp"
#include "driver/WarmStore.hpp"
#include "ir/DataLayout.hpp"
#include "link/VendorNotices.hpp"
#include "lowering/api/Emit.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "model/BodySummaries.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/FileLock.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "platform/VendorCatalog.hpp"
#include "Progress.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "StageTimer.hpp"
#include "support/ToolName.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "Target.hpp"
#include "WorkCounts.hpp"

// Sanitized builds (clang __has_feature, gcc __SANITIZE_*) exit through the
// normal return path.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define AGNI_NO_FAST_EXIT 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define AGNI_NO_FAST_EXIT 1
#endif
#endif
#ifndef AGNI_NO_FAST_EXIT
#define AGNI_NO_FAST_EXIT 0
#endif

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
auto MakeCheckCacheRequest(const FileRequest& fileRequest, const FilePlan& filePlan, const NoopRequest& noopRequest)
    -> CheckCacheRequest
{
    CheckCacheRequest req;
    req.m_Noop = noopRequest;
    req.m_Noop.m_DevSharedDeps = false;
    req.m_StdRoot = fileRequest.m_StdRoot;
    req.m_LanguageMode = fileRequest.m_LanguageMode;
    req.m_DenyWarnings = fileRequest.m_DenyWarnings;
    req.m_StrictBuild = fileRequest.m_StrictBuild;
    req.m_LintCheck = fileRequest.m_LintCheck;
    req.m_DocCheck = fileRequest.m_DocCheck;
    req.m_CheckConventions = fileRequest.m_CheckConventions;
    req.m_DocCommand = fileRequest.m_DocCommand;
    req.m_HasModels = !fileRequest.m_FileExport.m_Selector.empty();
    req.m_HasLayout = !fileRequest.m_LayoutPath.empty();
    req.m_HasPanicGate = !fileRequest.m_PanicGate.m_Entries.empty() || !fileRequest.m_PanicGate.m_AllowlistPath.empty();
    req.m_HasEmitDeps = !fileRequest.m_EmitDepsPath.empty();
    req.m_HasTestModules = !filePlan.m_TestModules.empty() || !fileRequest.m_TestModulesPath.empty() ||
                           fileRequest.m_TestBuild || fileRequest.m_BenchBuild;
    req.m_NoIncremental = fileRequest.m_NoIncremental;
    req.m_VerifyIncremental = false;
    req.m_ExplainCache = fileRequest.m_ExplainCache;
    req.m_Json = fileRequest.m_Json;
    req.m_TargetName = fileRequest.m_Target;
    req.m_DiagnosticVersion = fileRequest.m_Version;
    return req;
}

auto DetailTimingsPathIfEnabled(const FileRequest& request) -> std::optional<Fs::path>
{
    if (request.m_TimingsPath.empty())
    {
        return std::nullopt;
    }
    const auto k_DetailEnv = TryEnvironmentValue("AGNI_INTERNAL_TIMINGS_DETAIL");
    if (!k_DetailEnv || !*k_DetailEnv || **k_DetailEnv != "1")
    {
        return std::nullopt;
    }
    Fs::path detailPath = request.m_TimingsPath;
    detailPath += ".detail.json";
    return detailPath;
}

auto FormatHeaderDigestRecord(const Digest& secret, const std::string& headerPath, const std::string& text)
    -> std::string
{
    constexpr std::string_view k_Header = "agni-header-digest 1\n";
    constexpr std::string_view k_MacDomain = "agni-header-digest-mac-1\n";
    const Digest k_Digest = ProductDigest(secret, text);
    std::string body;
    body.reserve(160 + headerPath.size());
    body += "size ";
    body += std::to_string(text.size());
    body += "\ndigest ";
    body += ToHex(k_Digest);
    body += "\npath ";
    body += std::to_string(headerPath.size());
    body.push_back(':');
    body += headerPath;
    body += "\nend\n";
    Hasher macHasher(secret);
    macHasher.Update(k_MacDomain).Update(body);
    std::string out;
    out.reserve(k_Header.size() + 4 + 64 + 1 + body.size());
    out += k_Header;
    out += "mac ";
    out += ToHex(macHasher.GetDigest());
    out.push_back('\n');
    out += body;
    return out;
}
} // namespace

auto FileSession::Execute(FileAttempt attempt) -> std::expected<int, SummaryStale>
{
    const auto k_Fail = [&](std::string code, std::string message) -> int
    {
        ::Agni::RecordFailure(m_Source,
                              Diagnostic{std::move(code), std::move(message), {0, 0}, m_Source.Locate({0, 0})});
        return 1;
    };
    const auto k_Cancelled = [&](std::string_view stage) -> bool
    {
        if (!DaemonCheckCancelStage(stage))
        {
            return false;
        }
        m_Source.m_Diagnostics.clear();
        m_Source.m_Warnings.clear();
        ClearThreadBail();
        m_Timings.RecordReason("warm_outcome", "cancelled");
        return true;
    };
    const bool k_Retry = attempt == FileAttempt::WithoutSummaries;
    if (k_Retry)
    {
        m_Timings.RestoreRetryState();
    }
    else
    {
        Timings::ClearRetryState();
        ResetSchedulerTraceForRequest();
    }
    const auto k_RetryStale = [&](SummaryStale stale) -> std::expected<int, SummaryStale>
    {
        m_Timings.RecordSessionRetry("summary_stale");
        m_Timings.SaveRetryState();
        return std::unexpected(stale);
    };
    const auto& exporter = m_FileRequest.m_FileExport.m_Exporter;
    CHeader libraryHeader;
    FilePlan filePlan(m_FileRequest, m_Source);
    if (!filePlan.m_Ok)
    {
        return 1;
    }
    const IrFaultPlan k_FaultPlan;
    const auto k_Fault = k_FaultPlan.Mode();
    BuildIdentity buildIdentity(m_FileRequest, filePlan, m_Source, Agni::k_CompilerBuildId);
    if (!buildIdentity.m_Ok)
    {
        return 1;
    }
    const auto k_SlotFor = [&](const Fs::path& destination)
    {
        return CacheSlot(m_Source.m_Path, destination, filePlan.m_Option, m_FileRequest.m_TraceResources,
                         filePlan.m_SanitizeKey, filePlan.m_LtoKey);
    };
    std::optional<FileLock> outputLock;
    auto initialSlot = k_SlotFor(buildIdentity.m_Request.m_RequestedOutput);
    const auto k_InputManifestFile = NoopManifestFile(buildIdentity.m_Request);
    NoopProbe inputProbe(m_FileRequest, buildIdentity.m_Request, m_Timings, k_Fault);
    // Policy edits never invalidate native products. Validate before returning a
    // cached build.
    const bool k_BypassFastCache = !m_FileRequest.m_EmitKinds.empty() || m_FileRequest.m_HotReload ||
                                   m_FileRequest.m_Coverage || m_FileRequest.m_IncludeFixes;
    if (inputProbe.m_Hit && !m_FileRequest.m_StrictBuild && !k_BypassFastCache)
    {
        return ReuseOutput(*this, buildIdentity.m_Request, *inputProbe.m_Hit);
    }
    std::optional<BoundedRead> checkEntryRead;
    bool checkVerifyHit = false;
    const auto k_FinishVerify = [&](int code) -> int
    {
        if (checkVerifyHit && (code != 0 || !m_Source.m_Diagnostics.empty() || !m_Source.m_Warnings.empty()))
        {
            return k_Fail("E9000", "check cache verify mismatch");
        }
        return code;
    };
    if (m_FileRequest.m_Command == "check" && m_FileRequest.m_EmitKinds.empty() && !m_FileRequest.m_IncludeFixes)
    {
        const auto k_CheckCheckedEnv = TryEnvironmentValue("AGNI_INTERNAL_CHECK_CACHE_CHECKED");
        const bool k_CheckAlreadyChecked =
            k_CheckCheckedEnv && *k_CheckCheckedEnv == std::optional<std::string>("miss");
        if (k_CheckAlreadyChecked)
        {
            (void)ProcessVariable("AGNI_INTERNAL_CHECK_CACHE_CHECKED").Apply();
            m_Timings.RecordReason("check_miss_reason", "skipped_already_checked");
        }
        else if (k_Fault != IrFault::None)
        {
            m_Timings.RecordReason("check_miss_reason", "fault_mode");
        }
        else
        {
            const auto k_CheckReq = MakeCheckCacheRequest(m_FileRequest, filePlan, buildIdentity.m_Request);
            auto probe = ProbeCheckCache(k_CheckReq, m_Timings);
            if (probe.m_Mode == CheckCacheMode::Use && probe.m_Hit)
            {
                m_Timings.m_Hit = true;
                if (!m_FileRequest.m_TimingsPath.empty())
                {
                    if (const auto k_DetailPath = DetailTimingsPathIfEnabled(m_FileRequest))
                    {
                        bool detailConflict = false;
                        if (!m_FileRequest.m_SourcePlanPath.empty() &&
                            SamePath(*k_DetailPath, m_FileRequest.m_SourcePlanPath))
                        {
                            detailConflict = true;
                        }
                        if (!detailConflict && filePlan.m_SourcePlan)
                        {
                            for (const auto& [k_Id, k_Package] : filePlan.m_SourcePlan->m_Packages)
                            {
                                (void)k_Id;
                                if (!k_Package.m_Entry.empty() && SamePath(*k_DetailPath, k_Package.m_Entry))
                                {
                                    detailConflict = true;
                                    break;
                                }
                            }
                        }
                        if (!detailConflict)
                        {
                            std::error_code absent;
                            const auto k_DestSize = Fs::file_size(*k_DetailPath, absent);
                            if (!absent)
                            {
                                for (const auto& file : probe.m_Hit->m_Manifest.m_Files)
                                {
                                    if (file.m_Size == k_DestSize && SamePath(*k_DetailPath, file.m_Path))
                                    {
                                        detailConflict = true;
                                        break;
                                    }
                                }
                            }
                            else
                            {
                                std::error_code existsEc;
                                if (Fs::exists(*k_DetailPath, existsEc) || existsEc)
                                {
                                    detailConflict = true;
                                }
                            }
                        }
                        if (detailConflict)
                        {
                            return k_Fail("E0005", "timings detail must not overwrite an input source");
                        }
                    }
                    const bool k_LlvmLoaded = NativeTools::IsLlvmMapped();
                    if (auto wr = TryWriteWholeFile(m_FileRequest.m_TimingsPath, m_Timings.Json(k_LlvmLoaded)); !wr)
                    {
                        return k_Fail("E9000", wr.error());
                    }
                    if (auto wr = m_Timings.WriteCompanionDetail(m_FileRequest.m_TimingsPath, k_LlvmLoaded); !wr)
                    {
                        return k_Fail("E9000", wr.error());
                    }
                }
                Progress::Stop();
                if (m_FileRequest.m_ExplainCache && !probe.m_Explain.empty())
                {
                    std::cerr << probe.m_Explain;
                }
                std::cout << probe.m_Hit->m_Stdout;
                std::cerr << probe.m_Hit->m_Stderr;
                return 0;
            }
            if (m_FileRequest.m_ExplainCache && !probe.m_Explain.empty())
            {
                const Progress::Hold k_Quiet;
                std::cerr << probe.m_Explain;
            }
            if (probe.m_Mode == CheckCacheMode::Verify && probe.m_Hit)
            {
                checkVerifyHit = true;
            }
            if (probe.m_EntryRead)
            {
                checkEntryRead = std::move(*probe.m_EntryRead);
            }
        }
    }
    const WorkScope k_WorkScope(m_FileRequest.m_TimingsPath.empty() ? nullptr : &m_Timings.m_Counters.m_Work);
    filePlan.ResolveNativeCpu();
    auto entry = m_Timings.Measure("read",
                                   [&]
                                   {
                                       return inputProbe.m_EntryRead ? std::move(*inputProbe.m_EntryRead)
                                              : checkEntryRead ? std::move(*checkEntryRead)
                                                               : ReadBounded(m_FileRequest.m_Input, SourceSizeLimit());
                                   });
    if (entry.m_Status == BoundedRead::Status::TooLarge)
    {
        return k_FinishVerify(k_Fail("E0002", "source exceeds " + SourceSizeLimitText()));
    }
    if (entry.m_Status == BoundedRead::Status::NotRegular)
    {
        return k_FinishVerify(k_Fail("E0005", "source input must be a regular file"));
    }
    if (entry.m_Status != BoundedRead::Status::Ok)
    {
        return k_FinishVerify(k_Fail("E9000", "cannot read " + m_FileRequest.m_Input.string()));
    }
    m_Source.m_Text = std::move(entry.m_Text);
    m_Active = "syntax";
    bool sourceValid = false;
    auto tokens = m_Timings.Measure("lex",
                                    [&]
                                    {
                                        sourceValid = m_Source.TryValidate();
                                        return sourceValid ? Lex(m_Source) : std::vector<Token>{};
                                    });
    if (!sourceValid || HasThreadBail())
    {
        return k_FinishVerify(1);
    }
    auto module = m_Timings.Measure("parse",
                                    [&]
                                    {
                                        ParseOptions parseOptions;
                                        parseOptions.m_LanguageMode = m_FileRequest.m_LanguageMode;
                                        return Parse(m_Source, tokens, parseOptions);
                                    });
    if (k_Cancelled("after_parse"))
    {
        return 130;
    }
    if (HasThreadBail())
    {
        return k_FinishVerify(1);
    }
    // Recovered syntax errors: what parsed still loads and type-checks (D203,
    // D227).
    const bool k_SyntaxFailed = !m_Source.m_Diagnostics.empty();
    if (filePlan.m_SourcePlan)
    {
        RegisterPackageNames(*filePlan.m_SourcePlan); // D237: the CLI holds one plan
    }
    AppendTestImports(filePlan, module);
    const bool k_IsExec = m_FileRequest.m_Command != "check" && !m_FileRequest.m_TestBuild &&
                          !m_FileRequest.m_BenchBuild && !filePlan.m_Library;
    auto warm = TryWarmRecheck(*this, filePlan, buildIdentity, module, {k_IsExec, k_Retry, k_SyntaxFailed, k_Fault});
    if (k_Cancelled("after_warm"))
    {
        warm.m_Cached.reset();
        warm.m_Pin.Release();
        return 130;
    }
    if (!warm.m_Eligible)
    {
        m_Timings.RecordReason("warm_outcome", "ineligible");
        if (!warm.m_IneligibleReason.empty())
        {
            m_Timings.RecordReason("warm_ineligible_reason", warm.m_IneligibleReason);
        }
    }
    else if (warm.m_Reused && warm.m_DirtyUnits.empty())
    {
        m_Timings.RecordReason("warm_outcome", "hit_clean");
    }
    else if (warm.m_Reused && !warm.m_RootDirty)
    {
        m_Timings.RecordReason("warm_outcome", "hit_non_root");
    }
    else if (warm.m_Reused)
    {
        m_Timings.RecordReason("warm_outcome", "hit_root");
    }
    else
    {
        m_Timings.RecordReason("warm_outcome", "miss");
        if (!warm.m_MissReason.empty())
        {
            m_Timings.RecordReason("warm_miss_reason", warm.m_MissReason);
        }
    }
    if (HasThreadBail() || (!m_Source.m_Diagnostics.empty() && !k_SyntaxFailed))
    {
        return k_FinishVerify(1);
    }
    SnapshotPlan snapshots;
    {
        const StageScope k_SnapLoadScope("snapshots_load");
        if (auto loadedSnaps = snapshots.Load(m_FileRequest, filePlan, buildIdentity, inputProbe, m_Timings,
                                              {warm.m_Reused, k_Retry, k_SyntaxFailed, k_Fault});
            !loadedSnaps)
        {
            return k_FinishVerify(k_Fail("E9000", loadedSnaps.error()));
        }
    }
    SummaryPlan summaryPlan(m_FileRequest.m_CacheRoot, std::move(initialSlot));
    const auto& requestSlot = summaryPlan.k_RequestSlot;
    {
        const StageScope k_SumReadScope("summary_read");
        if (auto readSum = summaryPlan.Read(m_FileRequest, filePlan, buildIdentity, inputProbe, snapshots, m_Timings,
                                            {warm.m_Reused, k_Retry, k_Fault});
            !readSum)
        {
            return k_FinishVerify(k_Fail("E9000", readSum.error()));
        }
    }
    auto& summaries = summaryPlan.m_Bodies;
    if (!m_FileRequest.m_FileExport.m_Selector.empty())
    {
        m_Models = exporter.m_Open(m_Source, m_FileRequest.m_FileExport.m_Selector);
        if (!m_Models || !m_Source.m_Diagnostics.empty())
        {
            return k_FinishVerify(1);
        }
    }
    Program program;
    ModuleLoad modules;
    modules.Load(*this, filePlan, module, warm, snapshots, summaries ? &*summaries : nullptr, program, k_SyntaxFailed);
    if (HasThreadBail() || (m_Models && !m_Source.m_Diagnostics.empty()))
    {
        return k_FinishVerify(1);
    }
    std::optional<OutputGuard> outputGuard;
    outputGuard.emplace(m_FileRequest, filePlan.m_SourcePlan.get(), program);
    const auto k_DetailPath = DetailTimingsPathIfEnabled(m_FileRequest);
    const auto k_CheckEarlyOutputs = [&]() -> std::optional<int>
    {
        if (!m_FileRequest.m_TimingsPath.empty() && outputGuard->Protects(m_FileRequest.m_TimingsPath))
        {
            return k_FinishVerify(k_Fail("E0005", "timings must not overwrite an input source"));
        }
        if (k_DetailPath && outputGuard->Protects(*k_DetailPath))
        {
            return k_FinishVerify(k_Fail("E0005", "timings detail must not overwrite an input source"));
        }
        if (!m_FileRequest.m_EmitDepsPath.empty() && outputGuard->Protects(m_FileRequest.m_EmitDepsPath))
        {
            return k_FinishVerify(k_Fail("E0005", "depfile must not overwrite an input source"));
        }
        if (!m_FileRequest.m_LayoutPath.empty() && outputGuard->Protects(m_FileRequest.m_LayoutPath))
        {
            return k_FinishVerify(k_Fail("E0005", "layout report must not overwrite an input source"));
        }
        if (!m_FileRequest.m_OptimizationReportPath.empty() &&
            outputGuard->Protects(m_FileRequest.m_OptimizationReportPath))
        {
            return k_FinishVerify(k_Fail("E0005", "optimization report must not overwrite an input source"));
        }
        if (!m_FileRequest.m_EmitAsmPath.empty() && outputGuard->Protects(m_FileRequest.m_EmitAsmPath))
        {
            return k_FinishVerify(k_Fail("E0005", "assembly output must not overwrite an input source"));
        }
        if (!m_FileRequest.m_EmitOptIrPath.empty() && outputGuard->Protects(m_FileRequest.m_EmitOptIrPath))
        {
            return k_FinishVerify(k_Fail("E0005", "optimized IR output must not overwrite an input source"));
        }
        if (!m_FileRequest.m_HeaderPath.empty())
        {
            if (outputGuard->Protects(m_FileRequest.m_HeaderPath))
            {
                return k_FinishVerify(k_Fail("E0005", "emitted header must not overwrite an input source"));
            }
            if (!m_FileRequest.m_TimingsPath.empty() &&
                SamePath(m_FileRequest.m_HeaderPath, m_FileRequest.m_TimingsPath))
            {
                return k_FinishVerify(k_Fail("E0005", "emitted header and timings destinations must differ"));
            }
            if (k_DetailPath && SamePath(m_FileRequest.m_HeaderPath, *k_DetailPath))
            {
                return k_FinishVerify(k_Fail("E0005", "emitted header and timings detail destinations must differ"));
            }
            if (!m_FileRequest.m_EmitDepsPath.empty() &&
                SamePath(m_FileRequest.m_HeaderPath, m_FileRequest.m_EmitDepsPath))
            {
                return k_FinishVerify(k_Fail("E0005", "emitted header and depfile destinations must differ"));
            }
            if (!m_FileRequest.m_LayoutPath.empty() && SamePath(m_FileRequest.m_HeaderPath, m_FileRequest.m_LayoutPath))
            {
                return k_FinishVerify(k_Fail("E0005", "emitted header and layout report destinations must differ"));
            }
            if (!m_FileRequest.m_OptimizationReportPath.empty() &&
                SamePath(m_FileRequest.m_HeaderPath, m_FileRequest.m_OptimizationReportPath))
            {
                return k_FinishVerify(
                    k_Fail("E0005", "emitted header and optimization report destinations must differ"));
            }
            if (!m_FileRequest.m_EmitAsmPath.empty() &&
                SamePath(m_FileRequest.m_HeaderPath, m_FileRequest.m_EmitAsmPath))
            {
                return k_FinishVerify(k_Fail("E0005", "emitted header and assembly output destinations must differ"));
            }
            if (!m_FileRequest.m_EmitOptIrPath.empty() &&
                SamePath(m_FileRequest.m_HeaderPath, m_FileRequest.m_EmitOptIrPath))
            {
                return k_FinishVerify(
                    k_Fail("E0005", "emitted header and optimized IR output destinations must differ"));
            }
            std::error_code hdrStEc;
            const auto k_HdrSt = Fs::symlink_status(m_FileRequest.m_HeaderPath, hdrStEc);
            if (!hdrStEc && Fs::is_directory(k_HdrSt))
            {
                return k_FinishVerify(
                    k_Fail("E0005", "emitted header path is a directory: " + m_FileRequest.m_HeaderPath.string()));
            }
        }
        return std::nullopt;
    };
    if (const auto k_Rejected = k_CheckEarlyOutputs())
    {
        return *k_Rejected;
    }
    if (!warm.m_Reused)
    {
        {
            const StageScope k_FnReuseScope("fn_reuse_plan");
            if (auto fnPlan = summaryPlan.PrepareFnReuse(m_FileRequest, filePlan, buildIdentity, inputProbe, program,
                                                         m_Timings, warm.m_Reused, k_Retry, k_SyntaxFailed, k_Fault);
                !fnPlan)
            {
                return k_FinishVerify(k_Fail("E9000", fnPlan.error()));
            }
        }
        const auto k_ReclaimFailedBefore = m_Timings.m_Snapshots.m_ReclaimFailed;
        auto checked = CheckFileProgram(*this, filePlan, modules, snapshots, program, summaries ? &*summaries : nullptr,
                                        {k_IsExec, k_SyntaxFailed});
        if (!checked)
        {
            return k_RetryStale(checked.error());
        }
        if (m_Timings.m_Snapshots.m_ReclaimFailed != k_ReclaimFailedBefore && !program.m_Units.empty())
        {
            // Snapshot reload replaced `program`; rebuild OutputGuard so no cached
            // unit/embedded indices survive from the discarded program (U-010).
            outputGuard.emplace(m_FileRequest, filePlan.m_SourcePlan.get(), program);
            if (const auto k_Rejected = k_CheckEarlyOutputs())
            {
                return *k_Rejected;
            }
        }
        if (!summaryPlan.VerifyFnReuse(program, m_Source))
        {
            return k_FinishVerify(1);
        }
        if (HasThreadBail() || !m_Source.m_Diagnostics.empty())
        {
            return k_FinishVerify(1);
        }
        libraryHeader = std::move(*checked);
    }
    if (k_Cancelled("before_publish"))
    {
        warm.m_Cached.reset();
        warm.m_Pin.Release();
        return 130;
    }
    const bool k_CheckWithEmit = m_FileRequest.m_Command == "check" && !m_FileRequest.m_EmitKinds.empty();
    const std::string k_SavedCommand = m_FileRequest.m_Command;
    if (k_CheckWithEmit)
    {
        m_FileRequest.m_Command = "check-emit";
    }
    auto action = [&]
    {
        const StageScope k_CheckedScope("checked_actions");
        return RunCheckedActions(*this, filePlan, program, buildIdentity, inputProbe, *outputGuard, warm,
                                 summaries ? &*summaries : nullptr,
                                 summaryPlan.m_FnReusePlan ? &*summaryPlan.m_FnReusePlan : nullptr);
    }();
    if (k_CheckWithEmit)
    {
        m_FileRequest.m_Command = k_SavedCommand;
    }
    if (!action)
    {
        return k_RetryStale(action.error());
    }
    if (*action)
    {
        return k_FinishVerify(**action);
    }
    if (k_CheckWithEmit)
    {
        const bool k_DeniedWarnings =
            m_FileRequest.m_DenyWarnings && std::any_of(m_Source.m_Warnings.begin(), m_Source.m_Warnings.end(),
                                                        [](const auto& d)
                                                        {
                                                            return d.m_LintLevel != LintLevel::Info;
                                                        });
        if (k_DeniedWarnings)
        {
            Progress::Stop();
            m_Source.Report(m_FileRequest.m_Json, m_Checks, "check", m_FileRequest.m_Target, std::cout, std::cerr, true,
                            m_FileRequest.m_Version);
            return 1;
        }
        if (!m_FileRequest.HasEmitKind("dylib"))
        {
            auto emitted = EmitCheckArtifacts(*this, filePlan, program);
            if (!emitted)
            {
                return k_RetryStale(emitted.error());
            }
            return *emitted;
        }
    }
    m_Checks["code_generation"] = "not_run";
    m_Checks["link"] = "not_run";
    if (m_FileRequest.m_Output.empty() && !m_FileRequest.m_EmitDir.empty() && m_FileRequest.HasEmitKind("dylib"))
    {
        const std::string_view k_TargetOs = filePlan.m_Selected->m_Os;
        const std::string k_Stem = m_FileRequest.m_Input.stem().string();
        const std::string k_DylibName = k_TargetOs == "windows" ? (k_Stem + ".dll")
                                        : k_TargetOs == "macos" ? ("lib" + k_Stem + ".dylib")
                                                                : ("lib" + k_Stem + ".so");
        m_FileRequest.m_Output = m_FileRequest.m_EmitDir / k_DylibName;
    }
    if (!PrepareBuildOutput(*this, filePlan, buildIdentity, program, *outputGuard))
    {
        return 1;
    }
    if (!m_FileRequest.m_HeaderPath.empty() && SamePath(m_FileRequest.m_Output, m_FileRequest.m_HeaderPath))
    {
        return k_Fail("E0005", "output and emitted header destinations must differ");
    }
    if (k_DetailPath)
    {
        if (SamePath(m_FileRequest.m_Output, *k_DetailPath))
        {
            return k_Fail("E0005", "output and timings detail destinations must differ");
        }
        if (!m_FileRequest.m_EmitDepsPath.empty() && SamePath(m_FileRequest.m_EmitDepsPath, *k_DetailPath))
        {
            return k_Fail("E0005", "depfile and timings detail destinations must differ");
        }
    }
    if (m_FileRequest.m_EmitObj)
    {
        auto emitted = EmitObjects(*this, filePlan, program, summaries ? &*summaries : nullptr);
        if (!emitted)
        {
            return k_RetryStale(emitted.error());
        }
        return *emitted;
    }
    // Concurrency protocol: every build writing `output` holds that output's lock
    // while it validates, builds and publishes, so its per-output cache
    // directories are never shared with a concurrent writer. The output lock
    // lives beside the output, not under the cache root: builds with different
    // --cache-root values (or working directories) that write the same output
    // must still serialize. agni-cache-5 (P1c 14b): the slot holds the CGU
    // manifest (D40), metadata.json, ir/ and staging; objects live in the shared
    // store `objects/`. Slots of agni-cache-4 (one whole-program key, cgu-<i>.o
    // per slot) are orphaned by the new name.
    const auto k_Slot = k_SlotFor(m_FileRequest.m_Output);
    if (const auto k_LinksOk = TryCheckCacheLinks(m_FileRequest.m_CacheRoot, k_Slot); !k_LinksOk)
    {
        return k_Fail("E9000", k_LinksOk.error());
    }
    const auto k_AbsPath = [](const Fs::path& p)
    {
        std::error_code ec;
        const auto k_Abs = Fs::absolute(p, ec);
        return ec ? p : k_Abs;
    };
    auto lock = FileLock::TryAcquire(k_AbsPath(m_FileRequest.m_Output).parent_path() /
                                     ("." + m_FileRequest.m_Output.filename().string() + (".agni-lock")));
    if (!lock)
    {
        return k_Fail("E9000", lock.error());
    }
    outputLock.emplace(std::move(*lock));
    const auto k_Cache = k_AbsPath(m_FileRequest.m_CacheRoot / k_Slot);
    std::error_code dirEc;
    Fs::create_directories(k_Cache, dirEc);
    if (dirEc)
    {
        return k_Fail("E9000", "cannot create cache directory " + k_Cache.string() + ": " + dirEc.message());
    }
    const auto k_ObjectDirectory = k_AbsPath(m_FileRequest.m_CacheRoot / "objects");
    Fs::create_directories(k_ObjectDirectory, dirEc);
    if (dirEc)
    {
        return k_Fail("E9000",
                      "cannot create object cache directory " + k_ObjectDirectory.string() + ": " + dirEc.message());
    }
    PartitionInputs inputs;
    auto preparedCgus =
        inputs.Prepare(m_FileRequest, filePlan, program, inputProbe, warm, snapshots, summaryPlan, m_Timings);
    if (!preparedCgus)
    {
        if (preparedCgus.error().m_Kind == ReachabilityError::Kind::SummaryStale)
        {
            return k_RetryStale(SummaryStale{});
        }
        return k_Fail("E9000", preparedCgus.error().m_Message);
    }
    if (!m_Source.m_Diagnostics.empty())
    {
        return 1;
    }
    const auto k_Cgus = std::move(*preparedCgus);
    {
        const auto& spec = k_Cgus.m_SpecStats;
        auto& gen = m_Timings.m_Generics;
        gen.m_Requests = spec.m_Requests;
        gen.m_UniqueIdentities = spec.m_UniqueIdentities;
        gen.m_SameRequestDedupHits = spec.m_SameRequestDedupHits;
        gen.m_Substitutions = spec.m_Substitutions;
        gen.m_SubstitutionCacheHits = spec.m_SubstitutionCacheHits;
        gen.m_BodiesCloned = spec.m_BodiesCloned;
        gen.m_ConcreteBorrowChecks = spec.m_ConcreteBorrowChecks;
        gen.m_VerdictCacheReuses = spec.m_VerdictCacheReuses;
        gen.m_PartitionMemoReuses = spec.m_PartitionMemoReuses;
        gen.m_ReachableInstances = spec.m_ReachableInstances;
        gen.m_AsyncPollHelpers = spec.m_AsyncPollHelpers;
        gen.m_BodySharingEligible = filePlan.m_DebugName == "none" ? spec.m_BodySharingEligible : 0;
        gen.m_BodySharingShared = filePlan.m_DebugName == "none" ? spec.m_BodySharingShared : 0;
        gen.m_TopFanOut = spec.m_TopFanOut;
    }
    const size_t k_CguCount = k_Cgus.m_Cgus.size();
    // Per-run scratch space: everything is produced here (or beside the output)
    // and renamed into place, so an interrupted build leaves no partially written
    // artifact behind.
    std::optional<ScratchDirectory> stagingScope;
    stagingScope.emplace(k_Cache / "staging");
    if (stagingScope->m_Error)
    {
        return k_Fail("E9000", *stagingScope->m_Error);
    }
    const auto& staging = *stagingScope;
    const bool k_UseStore = k_Fault == IrFault::None && !m_FileRequest.m_EmitLlvm &&
                            !m_FileRequest.WantsOptInspection() && m_FileRequest.m_EmitKinds.empty() &&
                            !m_FileRequest.m_HotReload && !m_FileRequest.m_Coverage;
    auto cacheSecret = CacheState::ResolveSecret(m_FileRequest, inputProbe, snapshots, k_UseStore);
    if (!cacheSecret)
    {
        return k_Fail("E9000", cacheSecret.error());
    }
    FileRequest cacheRequest = m_FileRequest;
    if (!k_UseStore)
    {
        cacheRequest.m_EmitLlvm = true;
    }
    CacheState cacheState(cacheRequest, k_Fault, *cacheSecret, k_Cache, k_ObjectDirectory);
    CguArtifacts artifacts(k_CguCount, k_Cgus.m_CrossUnitInline);
    // Reached extern C declarations' vendored and system link libraries (L5.1b,
    // D-C35): vendored archives linked on a miss; on a hit their notices file
    // must still be beside the output (D-C36).
    std::optional<StageScope> linkDemandsScope;
    linkDemandsScope.emplace("link_demands");
    const auto k_LinkDemandsRes = TryCollectProgramLinkDemands(program, k_Cgus, &TryVendorRoot);
    if (!k_LinkDemandsRes)
    {
        return k_Fail("E9000", k_LinkDemandsRes.error());
    }
    const auto& linkDemands = *k_LinkDemandsRes;
    const auto& vendorNeeded = linkDemands.m_VendorNeeded;
    if (!linkDemands.m_SystemLinks.empty() && !buildIdentity.m_LinkIdentity.empty())
    {
        buildIdentity.m_LinkIdentity += "\nsys-" + LinkLibrariesKey(linkDemands.m_SystemLinks);
    }
    // 6c review: the vendored install files (DEPS / ARCHIVES / NOTICE.txt, every
    // linked archive) join the link identity, so a changed archive or notice with
    // unchanged Agni objects relinks and rewrites the notices instead of taking
    // the CGU-hit path. The output's own notices file is a product, not an input
    // (its absence relinks, D-C36).
    if (!vendorNeeded.empty() && !buildIdentity.m_LinkIdentity.empty())
    {
        const std::string_view k_TargetName = filePlan.m_Selected->m_Name;
        std::error_code sdkVendorEc;
        const std::optional<Fs::path> k_SdkVendor =
            (filePlan.m_VerifiedSdk && Fs::is_directory(filePlan.m_VerifiedSdk->m_Root / "vendor", sdkVendorEc))
                ? std::optional<Fs::path>(filePlan.m_VerifiedSdk->m_Root / "vendor")
                : std::nullopt;
        const auto k_VendorDirRes =
            k_SdkVendor ? std::expected<Fs::path, std::string>(*k_SdkVendor) : TryVendorRoot(k_TargetName);
        if (!k_VendorDirRes)
        {
            return k_Fail("E9000", k_VendorDirRes.error());
        }
        const auto& vendorDir = *k_VendorDirRes;
        const auto k_Link = VendorLinkInputs(vendorNeeded, vendorDir, k_TargetName);
        buildIdentity.m_LinkIdentity += "\nvendor-inputs";
        const auto k_Notices = ThirdPartyNoticesPath(m_FileRequest.m_Output);
        const auto k_IsVendorArchive = [&](const Fs::path& file)
        {
            return std::find(k_Link.m_Archives.begin(), k_Link.m_Archives.end(), file) != k_Link.m_Archives.end();
        };
        for (const auto& file : VendorNoopInputs(k_Link, vendorDir, m_FileRequest.m_Output))
        {
            if (file == k_Notices)
            {
                continue;
            }
            const auto k_Limit = k_IsVendorArchive(file) ? k_ObjectSizeLimit : static_cast<uint64_t>(SourceSizeLimit());
            const auto k_Digest = cacheState.m_StatIndex.ProductDigestOf(file, k_Limit);
            buildIdentity.m_LinkIdentity +=
                "\n" + file.string() + "=" +
                (k_Digest ? std::to_string(k_Digest->m_Size) + ":" + ToHex(k_Digest->m_Digest)
                          : std::string("unreadable"));
            if (k_Digest)
            {
                m_Timings.m_Counters.m_BytesHashed += k_Digest->m_Size;
            }
        }
    }
    linkDemandsScope.reset();
    std::optional<UnitInputs> unitInputOpt;
    {
        const StageScope k_UnitInputsScope("unit_inputs");
        unitInputOpt.emplace(program, &m_Timings.m_Counters.m_BytesHashed,
                             !inputs.m_UnitInputs.empty() ? &inputs.m_UnitInputs : nullptr);
    }
    UnitInputs& unitInput = *unitInputOpt;
    // Test-only D05 fault hook: drop a planned object between plan and validation
    // so ArtifactValidation::CheckSummaries proves clean SummaryStale retry.
    if (!k_Retry && summaryPlan.m_BuildDemandPlan && summaryPlan.m_BuildDemandPlan->m_Stats.m_AdoptedSkips > 0)
    {
        if (const auto k_FaultEnv = TryEnvironmentValue("AGNI_INTERNAL_BUILD_REUSE_FAULT");
            k_FaultEnv && *k_FaultEnv && **k_FaultEnv == "drop-object")
        {
            if (summaryPlan.m_LoadedBuildDemand)
            {
                for (const auto& prevCgu : summaryPlan.m_LoadedBuildDemand->m_Cgus)
                {
                    if (!prevCgu.m_IsInstances && !prevCgu.m_IsWholeProgram && !prevCgu.m_ModuleName.empty())
                    {
                        for (const auto& dec : summaryPlan.m_BuildDemandPlan->m_Decisions)
                        {
                            if (dec.m_ObjectValid && !dec.m_BodyRequired && dec.m_DemandFn &&
                                dec.m_DemandFn->m_ModuleName == prevCgu.m_ModuleName)
                            {
                                std::error_code rmEc;
                                Fs::remove(cacheState.k_Store.ObjectPath(prevCgu.m_CguKey), rmEc);
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
    const ArtifactValidation k_Validation{m_FileRequest, filePlan,  buildIdentity, program,   k_Cgus,
                                          k_Cache,       snapshots, cacheState,    artifacts, m_Timings};
    auto validated = k_Validation.Run(libraryHeader, unitInput, !vendorNeeded.empty(),
                                      summaries ? &*summaries : nullptr, warm, k_Retry);
    if (!validated)
    {
        return k_RetryStale(validated.error());
    }
    if (!m_Source.m_Diagnostics.empty())
    {
        return 1;
    }
    if (!summaryPlan.ObserveOrVerifyBuildReuse(m_FileRequest, program, k_Cgus, artifacts, m_Source, m_Timings))
    {
        return 1;
    }
    const bool k_Hit = *validated;
    // The record of the executable this build linked (none on a hit).
    std::optional<Digest> linked;
    // P2 b1: the linked executable's file_product_digest, read with its record
    // from the staged file published unchanged (rename), so the input manifest
    // need not re-read it.
    std::optional<FileDigest> linkedProduct;
    if (m_FileRequest.m_Verbose && !m_FileRequest.m_Json)
    {
        const Progress::Hold k_Quiet;
        std::cerr << '[' << k_ToolName << "] target=" << m_FileRequest.m_Target << " opt=" << m_FileRequest.m_OptLevel
                  << " debug=" << filePlan.m_DebugName
                  << " lto=" << (filePlan.m_LtoKey.empty() ? "off" : filePlan.m_LtoKey)
                  << " cgus=" << artifacts.m_Misses.size() << '/' << k_CguCount << " rebuilt\n";
    }
    if (!k_Hit)
    {
        m_Active = "code_generation";
        const Lowering::ErrorTraceScope k_ErrorTraceScope(m_FileRequest.m_ErrorTraces);
        // staged_ir: scratch for a rejected CGU's text (reject); the --emit-llvm
        // texts go to staging/ir/<i>.ll, the objects to staging/cgu-<i>.o.
        const auto k_StagedIr = staging.m_Path / "module.ll";
        const auto k_StagedIrs = staging.m_Path / "ir";
        const auto k_StagedRuntime = staging.m_Path / "panic.o";
        const auto k_StagedInt128 = staging.m_Path / "builtins.a";
        if (m_FileRequest.m_EmitLlvm)
        {
            std::error_code irEc;
            Fs::create_directories(k_StagedIrs, irEc);
            if (irEc)
            {
                return k_Fail("E9000",
                              "cannot create staged IR directory " + k_StagedIrs.string() + ": " + irEc.message());
            }
        }
        // Linked beside the output so the final rename stays on one volume, at a
        // fixed name (reproducible debug PDB + exe, D507) unless a foreign entry
        // holds it.
        const auto k_StagedLink = StageLinkOutput(m_FileRequest.m_Output);
        const RemoveOnExit k_StagedOutput(k_StagedLink.m_Executable);
        // H1.2a: a Windows debug link writes its PDB beside the staged executable
        // and both are published together, so a failed link leaves no partial PDB
        // and the published executable never names a stale one.
        const RemoveOnExit k_StagedPdb(k_StagedLink.m_Pdb);
        // RF2.a1: a Windows DLL's import library, published with it.
        auto implibName = k_StagedLink.m_Pdb;
        implibName.replace_extension(".implib.lib");
        const RemoveOnExit k_StagedImplib(implibName);
        std::optional<Progress::Scope> codegenStage;
        const EmissionBatch k_Emission{filePlan,  k_FaultPlan,    program,    k_Cgus,      libraryHeader,
                                       k_Cache,   staging.m_Path, k_StagedIr, k_StagedIrs, cacheState.k_Secret,
                                       unitInput, artifacts};
        if (const auto k_Emitted = k_Emission.Run(*this, codegenStage); !k_Emitted)
        {
            return k_RetryStale(k_Emitted.error());
        }
        if (!m_Source.m_Diagnostics.empty())
        {
            return 1;
        }
        {
            const StageScope k_PubObjScope("publish_objects");
            PublishBuiltObjects(program, k_Cgus, snapshots, cacheState, artifacts, m_FileRequest.m_Jobs);
        }
        m_Timings.m_Counters.m_CgusReused += k_CguCount - artifacts.m_Misses.size();
        m_Checks[m_Active] = "passed";
        m_Active = "link";
        const bool k_UsePersistentLinkCache = cacheState.k_UseStore && !m_FileRequest.m_NoIncremental;
        const bool k_WindowsOs = std::string_view(filePlan.m_Selected->m_Os) == "windows";
        const bool k_CoffIndexedBundle = k_WindowsOs && std::string_view(filePlan.m_Selected->m_Abi) == "msvc";
        std::optional<StageScope> linkPrepScope;
        linkPrepScope.emplace("link_prepare");
        const LinkRuntime k_Runtime(m_FileRequest, filePlan, buildIdentity, cacheState, linkDemands, m_Source,
                                    k_StagedRuntime, k_StagedInt128, k_UsePersistentLinkCache);
        if (!k_Runtime.m_Ok)
        {
            return 1;
        }
        const size_t k_LinkThreads = DefaultCodegenWorkers(SIZE_MAX, m_FileRequest.m_OptLevel, m_FileRequest.m_Jobs);
        const SharedDependencyPlan k_SharedPlan{m_FileRequest, filePlan,  buildIdentity, program,
                                                k_Cgus,        artifacts, k_Runtime,     staging,
                                                cacheState,    m_Timings, k_LinkThreads};
        linkPrepScope.reset();
        const auto k_Shared = k_SharedPlan.Prepare(k_WindowsOs, k_UsePersistentLinkCache);
        linkPrepScope.emplace("link_prepare");
        const auto k_LinkInputs =
            OrderLinkInputs(k_SharedPlan, k_Shared, k_CoffIndexedBundle, k_UsePersistentLinkCache);
        const bool k_IsReloadable = m_FileRequest.m_LibraryKind == "reloadable";
        const std::string k_ReloadNonce = k_IsReloadable ? UniqueStagingSuffix() : std::string();
        const NativeCommandPlan k_Command{m_FileRequest,
                                          filePlan,
                                          program,
                                          libraryHeader,
                                          k_Runtime,
                                          staging,
                                          k_StagedOutput,
                                          k_StagedImplib,
                                          k_StagedPdb,
                                          k_Cache,
                                          k_ReloadNonce,
                                          k_WindowsOs,
                                          k_IsReloadable,
                                          filePlan.m_CrossSdk ? &*filePlan.m_CrossSdk : nullptr,
                                          filePlan.m_CrossTools ? &*filePlan.m_CrossTools : nullptr};
        auto invocation = k_Command.Prepare(m_Source, k_Shared, k_LinkInputs, k_LinkThreads);
        linkPrepScope.reset();
        if (!invocation)
        {
            if (!m_Source.m_Diagnostics.empty())
            {
                return 1;
            }
            return k_Fail("E9000", invocation.error());
        }
        ++m_Timings.m_Counters.m_ProcessesSpawned;
        const Progress::Scope k_LinkStage(Progress::Stage::Link, 1);
        if (!invocation->Execute(m_Source, m_Timings))
        {
            return 1;
        }
        const LinkPublication k_Publication{m_FileRequest,  filePlan,      buildIdentity,   k_Runtime,
                                            artifacts,      cacheState,    staging,         k_StagedOutput,
                                            k_StagedImplib, k_StagedPdb,   k_StagedRuntime, k_StagedIrs,
                                            k_Cache,        k_ReloadNonce, k_IsReloadable};
        auto published = k_Publication.Publish(m_Source, m_Timings, k_Shared, linkedProduct);
        if (!published)
        {
            return k_Fail("E9000", published.error());
        }
        linked = *published;
        if (filePlan.m_HotReload || m_FileRequest.m_HotReload || m_FileRequest.HasEmitKind("dylib"))
        {
            if (auto sidecar = WriteHotReloadSidecar(m_FileRequest, filePlan, program); !sidecar)
            {
                return k_Fail("E9000", sidecar.error());
            }
            if (!m_FileRequest.m_EmitDir.empty() && m_FileRequest.HasEmitKind("dylib"))
            {
                const Fs::path k_Dst = m_FileRequest.m_EmitDir / m_FileRequest.m_Output.filename();
                if (outputGuard->Protects(k_Dst))
                {
                    return k_Fail("E0005", "dylib copy must not overwrite an input source");
                }
                std::error_code ec;
                Fs::create_directories(m_FileRequest.m_EmitDir, ec);
                if (ec)
                {
                    return k_Fail("E9000",
                                  "cannot create --emit-dir " + m_FileRequest.m_EmitDir.string() + ": " + ec.message());
                }
                std::error_code eqEc;
                if (!Fs::equivalent(m_FileRequest.m_Output, k_Dst, eqEc) || eqEc)
                {
                    Fs::copy_file(m_FileRequest.m_Output, k_Dst, Fs::copy_options::overwrite_existing, ec);
                    if (ec)
                    {
                        return k_Fail("E9000", "cannot copy dylib to " + k_Dst.string() + ": " + ec.message());
                    }
                }
            }
        }
    }
    else
    {
        m_Timings.m_Hit = true;
        m_Timings.m_Counters.m_CgusReused += k_CguCount;
        // A hit is never an --emit-llvm build (D59): IR an earlier one left
        // describes another build.
        std::error_code staleIr;
        Fs::remove_all(cacheState.k_IrDirectory, staleIr);
    }
    m_Checks["code_generation"] = "passed";
    m_Checks["link"] = "passed";
    m_Active.clear();
    if (k_Cancelled("before_publish"))
    {
        warm.m_Cached.reset();
        warm.m_Pin.Release();
        return 130;
    }
    // metadata.json, the CGU manifest and the input manifest (stage `metadata`).
    StageScope records("metadata");
    const BuildMetadata k_Metadata{m_FileRequest, program, k_Cgus, cacheState, artifacts, m_Timings};
    auto sourceFingerprintsRes = k_Metadata.Write(m_Source, filePlan, warm, k_Cache);
    if (!sourceFingerprintsRes)
    {
        return k_Fail("E9000", sourceFingerprintsRes.error());
    }
    auto sourceFingerprints = std::move(*sourceFingerprintsRes);
    if (linked && cacheState.k_UseStore)
    {
        if (auto pub = PublishObjectManifest(k_Cgus, cacheState, artifacts, *linked); !pub)
        {
            return k_Fail("E9000", pub.error());
        }
    }
    // RF2.b1: the header after the library it describes (CGU-hit builds too);
    // unchanged bytes are left alone so a host build does not see a newer header.
    if (!m_FileRequest.m_HeaderPath.empty())
    {
        const auto k_Current = ReadBounded(m_FileRequest.m_HeaderPath, libraryHeader.m_Text.size() + 1);
        if (k_Current.m_Status != BoundedRead::Status::Ok || k_Current.m_Text != libraryHeader.m_Text)
        {
            std::error_code hdrEc;
            Fs::create_directories(m_FileRequest.m_HeaderPath.parent_path(), hdrEc);
            if (hdrEc)
            {
                return k_Fail("E9000", "cannot create header directory " +
                                           m_FileRequest.m_HeaderPath.parent_path().string() + ": " + hdrEc.message());
            }
            if (auto wr = TryReplaceFileContents(m_FileRequest.m_HeaderPath, libraryHeader.m_Text); !wr)
            {
                return k_Fail("E9000", wr.error());
            }
        }
        const std::string k_HeaderRecord =
            FormatHeaderDigestRecord(cacheState.k_Secret, m_FileRequest.m_HeaderPath.string(), libraryHeader.m_Text);
        if (auto wr = TryReplaceFileContents(k_Cache / "header-digest", k_HeaderRecord); !wr)
        {
            return k_Fail("E9000", wr.error());
        }
    }
    if (!warm.m_Reused)
    {
        if (auto pub = summaryPlan.Publish(m_FileRequest, snapshots, m_Timings,
                                           {program, k_Cgus, artifacts.m_Callees, inputs.m_UnitInputs,
                                            inputs.m_SummaryReachFile,
                                            inputs.m_SummaryReach ? &*inputs.m_SummaryReach : nullptr,
                                            inputs.m_StdReach ? &*inputs.m_StdReach : nullptr, cacheState.k_UseStore});
            !pub)
        {
            return k_Fail("E9000", pub.error());
        }
        if (auto pubBuild =
                summaryPlan.PublishBuildReuse(m_FileRequest, program, k_Cgus, artifacts, m_Source, m_Timings);
            !pubBuild)
        {
            return k_Fail("E9000", pubBuild.error());
        }
    }
    const InputPublication k_Publication{
        m_FileRequest, buildIdentity, program,
        cacheState,    m_Timings,     filePlan.m_VerifiedSdk ? &filePlan.m_VerifiedSdk->m_Root : nullptr};
    auto recordedInputs =
        k_Publication.Write(k_InputManifestFile, requestSlot, k_Slot, vendorNeeded, warm, linkedProduct, k_CguCount);
    if (!recordedInputs)
    {
        return k_Fail("E9000", recordedInputs.error());
    }
    auto [savedSourceDigests, vendorFiles] = std::move(*recordedInputs);
    cacheState.m_StatIndex.Save();
    records.Stop();
    // Scratch space belongs to the lock holder: remove it before releasing the
    // lock.
    stagingScope.reset();
    outputLock.reset();
    if (!m_FileRequest.m_TimingsPath.empty())
    {
        const bool k_LlvmLoaded = NativeTools::IsLlvmMapped();
        if (auto wr = TryWriteWholeFile(m_FileRequest.m_TimingsPath, m_Timings.Json(k_LlvmLoaded)); !wr)
        {
            return k_Fail("E9000", wr.error());
        }
        if (auto wr = m_Timings.WriteCompanionDetail(m_FileRequest.m_TimingsPath, k_LlvmLoaded); !wr)
        {
            return k_Fail("E9000", wr.error());
        }
    }
    if (!m_FileRequest.m_EmitDepsPath.empty())
    {
        if (auto dep = WriteDepfile(m_FileRequest, m_FileRequest.m_Output.string(),
                                    CollectDependencies(m_FileRequest, program, m_Models != nullptr, vendorFiles,
                                                        cacheState.m_PlacedDevDepsRuntime));
            !dep)
        {
            return k_Fail("E9000", dep.error());
        }
    }
    Progress::Stop();
    const bool k_WantsEmitSourceMapJson =
        m_FileRequest.m_Json &&
        (m_FileRequest.HasEmitKind("mir") || m_FileRequest.HasEmitKind("llvm-ir") || m_FileRequest.HasEmitKind("asm"));
    const bool k_SuppressReportStdout =
        (m_FileRequest.m_EmitStdout && !m_FileRequest.m_Json) || k_WantsEmitSourceMapJson;
    if (!k_SuppressReportStdout)
    {
        m_Source.Report(m_FileRequest.m_Json, m_Checks, m_FileRequest.m_Command, m_FileRequest.m_Target, std::cout,
                        std::cerr, false, m_FileRequest.m_Version);
    }
    else if (!m_Source.m_Warnings.empty())
    {
        m_Source.Report(false, m_Checks, m_FileRequest.m_Command, m_FileRequest.m_Target, std::cerr, std::cerr, false,
                        m_FileRequest.m_Version);
    }
    if (m_FileRequest.m_Command == "run")
    {
        if (!m_FileRequest.m_Runner.empty())
        {
            const auto k_Doctor = Cli::InspectTarget(*filePlan.m_Selected, m_FileRequest.m_TargetSdk, false);
            const Fs::path k_Sysroot =
                k_Doctor.m_Sdk.m_Sysroot.empty() ? Fs::path() : k_Doctor.m_Sdk.m_Path / k_Doctor.m_Sdk.m_Sysroot;
            const auto k_Exec = Cli::ResolveExecutionPlan(*filePlan.m_Selected, m_FileRequest.m_Runner, k_Sysroot);
            if (!k_Exec.Runnable())
            {
                return k_Fail("E0901", k_Exec.m_Remedy);
            }
            const auto k_Run = Cli::ExecuteWithPlan(k_Exec, m_FileRequest.m_Output, {}, 0, SIZE_MAX);
            std::cout.write(k_Run.m_Out.data(), static_cast<std::streamsize>(k_Run.m_Out.size()));
            std::cerr.write(k_Run.m_Err.data(), static_cast<std::streamsize>(k_Run.m_Err.size()));
            std::cout.flush();
            std::cerr.flush();
            if (k_Run.m_Kind == Cli::RunOutcomeKind::MissingRunner || k_Run.m_Kind == Cli::RunOutcomeKind::Timeout)
            {
                return k_Fail("E9000", k_Run.m_Detail);
            }
            return k_Run.m_ExitCode;
        }
        const auto k_RunRes = TryRunProcess({m_FileRequest.m_Output.string()});
        if (!k_RunRes)
        {
            return k_Fail("E9000", k_RunRes.error());
        }
        return *k_RunRes;
    }
    if (!m_FileRequest.m_Json && !k_SuppressReportStdout && m_FileRequest.m_Command != "check")
    {
        std::cout << "Built " << m_FileRequest.m_Output.string() << (k_Hit ? " (cache hit)" : "") << '\n';
    }
    WarmBuildData warmData{cacheState.k_Secret, inputs.m_UnitInputs,   sourceFingerprints,
                           savedSourceDigests,  inputs.m_SummaryReach, summaries ? &*summaries : nullptr};
    StoreWarmProgram(warm, m_Source, program, &warmData);
    // In daemon mode, NEVER call std::_Exit(0): return cleanly to the server
    // loop!
    if (DaemonIsServerProcess())
    {
        return 0;
    }
    // Everything is on disk and the lock is released: end the process without
    // destroying the program, token and module tables (about 50 ms on a 100k-line
    // build, P1c 13 G9). Not in sanitized builds: _Exit skips the sanitizer
    // finalizers (TSan's exit 66 on a report, ASan/LSan's leak check), which
    // would blind G10 and the asan suite on exactly the path where the CGU pool
    // runs. A normal return keeps them.
#if AGNI_NO_FAST_EXIT
    return 0;
#else
    std::cout.flush();
    std::fflush(nullptr);
    std::_Exit(0);
#endif
}
} // namespace Agni
