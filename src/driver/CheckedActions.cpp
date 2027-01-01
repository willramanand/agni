#include "driver/CheckedActions.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "base/Digest.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "doc/Check.hpp"
#include "doc/Html.hpp"
#include "doc/Model.hpp"
#include "doc/SourceTexts.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CheckCache.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FileExport.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/IrFaultPlan.hpp"
#include "driver/LayoutReport.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/OutputGuard.hpp"
#include "driver/PanicGate.hpp"
#include "driver/SummaryPlan.hpp"
#include "driver/WarmRecheck.hpp"
#include "driver/WarmStore.hpp"
#include "LintPolicy.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
namespace Fs = std::filesystem;

auto RecordError(Source& source, std::string code, std::string message) -> bool
{
    RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
    return false;
}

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

auto CheckLint(FileSession& session, const FilePlan& filePlan, const Program& program) -> bool
{
    const auto& fileRequest = session.m_FileRequest;
    const auto& exporter = fileRequest.m_FileExport.m_Exporter;
    auto& source = session.m_Source;
    auto& active = session.m_Active;
    auto& checks = session.m_Checks;
    active = "lint";
    if (auto lintDiags = TryLintWithPolicy(program, nullptr, fileRequest.m_StrictBuild, filePlan.m_SourcePlan.get(),
                                           exporter.m_GeneratedTree);
        !lintDiags)
    {
        return RecordError(source, "E0005", "invalid lint policy: " + lintDiags.error());
    }
    else
    {
        for (auto& d : *lintDiags)
        {
            (d.m_LintLevel >= LintLevel::Error ? source.m_Diagnostics : source.m_Warnings).push_back(std::move(d));
        }
    }
    if (!source.m_Diagnostics.empty())
    {
        return false;
    }
    checks[active] = "passed";
    active.clear();
    return true;
}

[[nodiscard]]
auto CheckPanics(FileSession& session, const FilePlan& filePlan, Program& program) -> std::expected<void, SummaryStale>
{
    auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& active = session.m_Active;
    auto& checks = session.m_Checks;
    // R6a-5 (D1009): opt-in; plain checks and builds never lower for it.
    if (fileRequest.m_PanicGate.m_Entries.empty())
    {
        RecordError(source, "E0005", "--panic-allowlist needs --deny-panic-from");
        return {};
    }
    active = "panics";
    fileRequest.m_PanicGate.m_Release = filePlan.m_Optimize;
    fileRequest.m_PanicGate.m_UnsafeChecks = filePlan.m_UnsafeChecks;
    if (const auto k_Checked = CheckPanicReachability(program, source, fileRequest.m_PanicGate); !k_Checked)
    {
        return std::unexpected(k_Checked.error());
    }
    if (!source.m_Diagnostics.empty())
    {
        return {};
    }
    checks[active] = "passed";
    active.clear();
    return {};
}

auto CheckDocumentation(FileSession& session, Program& program) -> bool
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& active = session.m_Active;
    auto& checks = session.m_Checks;
    if (fileRequest.m_DocCheck)
    {
        // Opt-in (D309): plain checks and builds never build doc data.
        active = "docs";
        for (auto& d : Doc::CheckDocs(program, fileRequest.m_StdRoot))
        {
            (d.m_Code.starts_with('W') ? source.m_Warnings : source.m_Diagnostics).push_back(std::move(d));
        }
        if (!source.m_Diagnostics.empty())
        {
            return false;
        }
        checks[active] = "passed";
        active.clear();
    }
    if (fileRequest.m_CheckConventions)
    {
        active = "conventions";
        for (auto& d : Doc::CheckConventions(program, fileRequest.m_StdRoot))
        {
            (d.m_Code.starts_with('W') ? source.m_Warnings : source.m_Diagnostics).push_back(std::move(d));
        }
        if (!source.m_Diagnostics.empty())
        {
            return false;
        }
        checks[active] = "passed";
        active.clear();
    }
    return true;
}

auto HasDeniedWarnings(const FileRequest& fileRequest, const Source& source) -> bool
{
    return fileRequest.m_DenyWarnings && std::any_of(source.m_Warnings.begin(), source.m_Warnings.end(),
                                                     [](const auto& d)
                                                     {
                                                         return d.m_LintLevel != LintLevel::Info;
                                                     });
}

auto WriteDocumentation(FileSession& session, const FilePlan& filePlan, const Program& program,
                        OutputGuard& outputGuard) -> int
{
    auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    const auto& checks = session.m_Checks;
    if (HasDeniedWarnings(fileRequest, source))
    {
        Progress::Stop();
        source.Report(false, checks, "check", fileRequest.m_Target, std::cout, std::cerr, true, fileRequest.m_Version);
        return 1;
    }
    Doc::SourceTexts sources;
    const auto k_Text =
        Doc::DocJson(program, filePlan.m_SourcePlan.get(), fileRequest.m_HtmlFormat ? &sources : nullptr);
    Progress::Stop();
    source.Report(false, checks, "check",
                  fileRequest.m_Target); // warnings, stderr
    if (fileRequest.m_HtmlFormat)
    {
        // Site pages from the same JSON (one source of truth, history.md#crux-doc
        // step 6).
        auto site = Doc::RenderSite(k_Text, sources);
        if (site.m_Error)
        {
            RecordError(source, "E0005", *site.m_Error);
            return 1;
        }
        std::error_code rootEc;
        const auto k_AbsRoot = Fs::absolute(fileRequest.m_DocOut, rootEc);
        const auto k_Root = (rootEc ? fileRequest.m_DocOut : k_AbsRoot).lexically_normal();
        for (const auto& page : site.m_Pages)
        { // check every page before writing any
            const auto k_Place = (k_Root / Fs::path(page.m_Path)).lexically_normal();
            const auto k_Inside = k_Place.lexically_relative(k_Root.has_filename() ? k_Root : k_Root.parent_path());
            if (Fs::path(page.m_Path).is_absolute() || k_Inside.empty() || *k_Inside.begin() == "..")
            {
                RecordError(source, "E0005", "doc page path leaves the output directory: " + page.m_Path);
                return 1;
            }
            if (outputGuard.Protects(k_Place))
            {
                RecordError(source, "E0005", "doc output must not overwrite an input source");
                return 1;
            }
        }
        for (const auto& page : site.m_Pages)
        {
            if (auto wr = TryWriteWholeFile((k_Root / Fs::path(page.m_Path)).lexically_normal(), page.m_Html); !wr)
            {
                RecordError(source, "E9000", wr.error());
                return 1;
            }
        }
        return 0;
    }
    if (fileRequest.m_DocOut.empty())
    {
        std::cout << k_Text;
    }
    else
    {
        std::error_code docEc;
        const auto k_AbsDoc = Fs::absolute(fileRequest.m_DocOut, docEc);
        fileRequest.m_DocOut = (docEc ? fileRequest.m_DocOut : k_AbsDoc).lexically_normal();
        if (outputGuard.Protects(fileRequest.m_DocOut))
        {
            RecordError(source, "E0005", "doc output must not overwrite an input source");
            return 1;
        }
        if (auto wr = TryWriteWholeFile(fileRequest.m_DocOut, k_Text); !wr)
        {
            RecordError(source, "E9000", wr.error());
            return 1;
        }
    }
    return 0;
}

auto PublishModels(FileSession& session, const Program& program, OutputGuard& outputGuard) -> bool
{
    const auto& fileRequest = session.m_FileRequest;
    const auto& exporter = fileRequest.m_FileExport.m_Exporter;
    auto& source = session.m_Source;
    const auto& models = session.m_Models;
    const auto k_Artifacts = models->Render(program);
    if (!source.m_Diagnostics.empty())
    {
        return false;
    }
    for (const auto& [k_Name, k_Bytes] : k_Artifacts)
    {
        const auto k_Path = fileRequest.m_FileExport.m_Output / k_Name;
        if (outputGuard.Protects(k_Path) ||
            (!fileRequest.m_TimingsPath.empty() && SamePath(k_Path, fileRequest.m_TimingsPath)) ||
            (!fileRequest.m_EmitDepsPath.empty() && SamePath(k_Path, fileRequest.m_EmitDepsPath)) ||
            (!fileRequest.m_LayoutPath.empty() && SamePath(k_Path, fileRequest.m_LayoutPath)))
        {
            return RecordError(source, "E0005", exporter.m_Conflict + k_Path.string());
        }
    }
    std::error_code dirEc;
    Fs::create_directories(fileRequest.m_FileExport.m_Output, dirEc);
    if (dirEc)
    {
        return RecordError(source, "E9000",
                           "cannot create export directory " + fileRequest.m_FileExport.m_Output.string() + ": " +
                               dirEc.message());
    }
    for (const auto& [k_Name, k_Bytes] : k_Artifacts)
    {
        const auto k_Path = fileRequest.m_FileExport.m_Output / k_Name;
        std::error_code ec;
        bool matches = false;
        if (Fs::is_regular_file(k_Path, ec) && !ec)
        {
            const auto k_ExistingSize = Fs::file_size(k_Path, ec);
            if (!ec && k_ExistingSize == k_Bytes.size())
            {
                auto existing = TryReadWholeFile(k_Path);
                if (!existing)
                {
                    return RecordError(source, "E9000", existing.error());
                }
                matches = (*existing == k_Bytes);
            }
        }
        if (!matches)
        {
            if (auto wr = TryReplaceFileContents(k_Path, k_Bytes); !wr)
            {
                return RecordError(source, "E9000", wr.error());
            }
        }
    }
    return true;
}

auto FinishCheck(FileSession& session, const FilePlan& filePlan, const BuildIdentity& buildIdentity, Program& program,
                 OutputGuard& outputGuard, WarmRecheck& warm, const BodySummaries* summaries,
                 const FnReusePlan* fnReusePlan) -> int
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    const auto& models = session.m_Models;
    const auto& checks = session.m_Checks;
    auto& timings = session.m_Timings;
    // Parametric check only: generic function bodies are instantiated on demand
    // during `build` for reachable instances (matching Rust monomorphization).
    const bool k_DeniedWarnings = HasDeniedWarnings(fileRequest, source);
    if (models && !k_DeniedWarnings)
    {
        if (!PublishModels(session, program, outputGuard))
        {
            return 1;
        }
    }
    const bool k_CleanSuccess = source.m_Diagnostics.empty() && source.m_Warnings.empty() && !k_DeniedWarnings;
    if (k_CleanSuccess && IrFaultPlan{}.Mode() == IrFault::None)
    {
        const auto k_CheckReq = MakeCheckCacheRequest(fileRequest, filePlan, buildIdentity.m_Request);
        std::optional<Digest> secret;
        (void)PublishCheckCache(k_CheckReq, program, source, secret, timings);
        (void)PublishFnSummaries(fileRequest, filePlan, buildIdentity, program, source, summaries, timings,
                                 fnReusePlan);
    }
    for (const auto& unit : program.m_Units)
    {
        for (const auto& f : unit->m_Module.m_Functions)
        {
            timings.m_Counters.m_BodiesUnparsed += f.m_LazyBody.m_End != 0 ? 1 : 0;
        }
    }
    if (!fileRequest.m_TimingsPath.empty())
    {
        timings.m_Counters.m_InstanceVerdictHits = program.m_InstanceVerdictCheckerHits;
        timings.m_Counters.m_InstanceVerdictMisses = program.m_InstanceVerdictCheckerMisses;
        timings.m_Counters.m_SplitSurfaceCutoffs = summaries ? summaries->m_SplitSurfaceCutoffs : 0;
        timings.m_Counters.m_SplitSurfaceInvalidations = summaries ? summaries->m_SplitSurfaceInvalidations : 0;
        timings.m_Counters.m_SummaryViewEdges = program.m_SummaryViewEdges;
        const bool k_LlvmLoaded = NativeTools::IsLlvmMapped();
        if (auto wr = TryWriteWholeFile(fileRequest.m_TimingsPath, timings.Json(k_LlvmLoaded)); !wr)
        {
            RecordError(source, "E9000", wr.error());
            return 1;
        }
        if (auto wr = timings.WriteCompanionDetail(fileRequest.m_TimingsPath, k_LlvmLoaded); !wr)
        {
            RecordError(source, "E9000", wr.error());
            return 1;
        }
    }
    if (!fileRequest.m_EmitDepsPath.empty())
    {
        if (auto dep = WriteDepfile(fileRequest, fileRequest.m_EmitDepsPath.string(),
                                    CollectDependencies(fileRequest, program, models != nullptr, {}));
            !dep)
        {
            RecordError(source, "E9000", dep.error());
            return 1;
        }
    }
    StoreWarmProgram(warm, source, program);
    Progress::Stop();
    source.Report(fileRequest.m_Json, checks, "check", fileRequest.m_Target, std::cout, std::cerr,
                  fileRequest.m_DenyWarnings, fileRequest.m_Version);
    return k_DeniedWarnings ? 1 : 0;
}
} // namespace

auto RunCheckedActions(FileSession& session, const FilePlan& filePlan, Program& program,
                       const BuildIdentity& buildIdentity, const NoopProbe& inputProbe, OutputGuard& outputGuard,
                       WarmRecheck& warm, const BodySummaries* summaries, const FnReusePlan* fnReusePlan)
    -> std::expected<std::optional<int>, SummaryStale>
{
    const auto& fileRequest = session.m_FileRequest;
    if (!fileRequest.m_LayoutPath.empty())
    {
        if (auto wr = TryWriteWholeFile(fileRequest.m_LayoutPath, LayoutReport(program)); !wr)
        {
            RecordError(session.m_Source, "E9000", wr.error());
            return std::optional<int>(1);
        }
    }
    if (fileRequest.m_LintCheck)
    {
        if (!CheckLint(session, filePlan, program))
        {
            return std::optional<int>(1);
        }
        if (inputProbe.m_Hit && fileRequest.m_StrictBuild)
        {
            return std::optional<int>(ReuseOutput(session, buildIdentity.m_Request, *inputProbe.m_Hit));
        }
    }
    if (!fileRequest.m_PanicGate.m_Entries.empty() || !fileRequest.m_PanicGate.m_AllowlistPath.empty())
    {
        if (const auto k_Panics = CheckPanics(session, filePlan, program); !k_Panics)
        {
            return std::unexpected(k_Panics.error());
        }
        if (!session.m_Source.m_Diagnostics.empty())
        {
            return std::optional<int>(1);
        }
    }
    if (!CheckDocumentation(session, program))
    {
        return std::optional<int>(1);
    }
    if (fileRequest.m_DocCommand)
    {
        return std::optional<int>(WriteDocumentation(session, filePlan, program, outputGuard));
    }
    if (fileRequest.m_Command == "check")
    {
        return std::optional<int>(
            FinishCheck(session, filePlan, buildIdentity, program, outputGuard, warm, summaries, fnReusePlan));
    }
    return std::optional<int>(std::nullopt);
}
} // namespace Agni
