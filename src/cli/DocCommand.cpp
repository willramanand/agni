#include "cli/DocCommand.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "borrow/Check.hpp"
#include "cli/CompilerInputs.hpp"
#include "cli/CompilerTransport.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "diagnostics/Recovery.hpp"
#include "doc/Check.hpp"
#include "driver/ModuleSession.hpp"
#include "model/Module.hpp"
#include "modules/SourcePlan.hpp"
#include "package/Features.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;
namespace Cp = Agni::Project;
namespace
{
// `agni doc --open`: hands `target` to the desktop opener and returns at once.
// The opener is never waited on (xdg-open may block until the browser exits);
// POSIX double-forks so no zombie is left, Windows spawns detached. False =
// Windows could not spawn it, or the POSIX fork failed; an `execlp` failure in
// the POSIX grandchild is not seen (true), since nothing waits on it.
auto OpenDetached(const std::string& opener, const std::string& target) -> bool
{
#ifdef _WIN32
    // The CRT joins argv unquoted; a site path holds no `"` on Windows.
    const std::string k_Quoted = "\"" + target + "\"";
    return _spawnlp(_P_DETACH, opener.c_str(), opener.c_str(), k_Quoted.c_str(), nullptr) != -1;
#else
    const pid_t k_Child = fork();
    if (k_Child < 0)
    {
        return false;
    }
    if (k_Child == 0)
    {
        setsid();
        if (fork() == 0)
        {
            const int k_Null = ::open("/dev/null", O_RDWR);
            if (k_Null >= 0)
            {
                dup2(k_Null, 0);
                dup2(k_Null, 1);
                dup2(k_Null, 2);
            }
            execlp(opener.c_str(), opener.c_str(), target.c_str(), static_cast<char*>(nullptr));
        }
        _exit(0);
    }
    int status = 0;
    waitpid(k_Child, &status, 0);
    return true;
#endif
}
} // namespace

auto EmitConventionViolations(const ProjectBuild& build, const Project::FeatureSets& featureSets,
                              const ProjectReport& report) -> std::expected<bool, Project::Error>
{
    const auto& graph = build.m_PackageGraph;
    const auto& options = build.m_Options;
    if (!options.m_Check.m_CheckConventions)
    {
        return false;
    }
    const auto& entryPkg = graph.m_Packages.at(graph.m_Entry);
    const auto k_Read = Agni::ReadBounded(entryPkg.m_Entry, size_t{256} * 1024 * 1024);
    if (k_Read.m_Status != Agni::BoundedRead::Status::Ok)
    {
        return std::unexpected(Project::Error("PKG0002", "cannot read entry source: " + entryPkg.m_Entry.string()));
    }
    const auto k_PlanTextRes = Cp::TryRenderSourcePlan(graph, featureSets, build.m_ProfileChain);
    if (!k_PlanTextRes)
    {
        return std::unexpected(k_PlanTextRes.error());
    }
    const std::string& planText = *k_PlanTextRes;
    std::vector<Agni::Diagnostic> findings;
    Agni::ClearThreadBail();
    const auto k_BailError = []()
    {
        const bool k_Cancelled = Agni::CurrentThreadBail() == Agni::ThreadBailKind::Cancelled;
        Agni::ClearThreadBail();
        return std::unexpected(
            Project::Error("PKG0002", k_Cancelled ? "compilation cancelled" : "compilation stopped"));
    };
    Agni::Source src{entryPkg.m_Entry.string(), k_Read.m_Text, {}};
    if (!src.TryValidate())
    {
        return std::unexpected(Project::Error("PKG0002", "compilation stopped"));
    }
    const auto k_Sp = Agni::TryReadSourcePlan(src, Fs::path(), &planText);
    if (!k_Sp)
    {
        return std::unexpected(Project::Error("PKG0002", "compilation stopped"));
    }
    const Agni::LanguageMode k_EffectiveLanguage = options.m_Build.m_LanguageMode.value_or(entryPkg.m_LanguageMode);
    Agni::ParseOptions parseOpts;
    parseOpts.m_LanguageMode = k_EffectiveLanguage;
    std::vector<Agni::Token> tokens;
    Agni::Module mod;
    if (!Agni::TryLex(src, tokens) || !Agni::TryParse(src, tokens, mod, parseOpts))
    {
        return std::unexpected(Project::Error("PKG0002", "compilation stopped"));
    }
    auto prog = Agni::LoadProgram(src, std::move(mod), entryPkg.m_Entry.parent_path(), k_Sp.get(),
                                  Agni::BuildConfig{&build.m_Selected}, nullptr, nullptr, false, k_EffectiveLanguage);
    if (Agni::HasThreadBail())
    {
        return k_BailError();
    }
    Agni::Check(prog, false);
    if (Agni::HasThreadBail())
    {
        return k_BailError();
    }
    uint64_t borrowWork = 0;
    if (!Agni::TryCheckBorrows(prog, borrowWork) || Agni::HasThreadBail())
    {
        return k_BailError();
    }
    findings = Agni::Doc::CheckConventions(prog);
    if (Agni::HasThreadBail())
    {
        return k_BailError();
    }
    if (findings.empty())
    {
        return false;
    }
    std::string firstMsg;
    for (const auto& f : findings)
    {
        const std::string k_LineMsg = "error[" + f.m_Code + "]: " + f.m_Message;
        if (firstMsg.empty())
        {
            firstMsg = k_LineMsg;
        }
        if (!report.m_Json && !options.m_Quiet)
        {
            std::cerr << k_LineMsg << "\n";
        }
    }
    report.Emit(1, "PKG0010", std::to_string(findings.size()) + " convention violation(s): " + firstMsg);
    return true;
}

auto RunDocCommand(const ProjectBuild& build, const Project::FeatureSets& featureSets, ProjectReport& report)
    -> std::expected<int, Project::Error>
{
    const auto& options = build.m_Options;
    const auto& root = build.m_Root;
    const auto& customCacheRoot = build.m_CustomCacheRoot;
    const bool k_CustomCache = !customCacheRoot.empty();
    if (!report.m_Graph)
    {
        return std::unexpected(Project::Error("PKG0010", "missing package graph"));
    }
    const auto& graph = *report.m_Graph;
    const auto& entry = graph.m_Packages.at(graph.m_Entry);
    const auto k_DocStateDir = std::string(".agni");
    if (!k_CustomCache)
    {
        if (const auto k_Ok = Agni::TryRequireNoLinks(root, Fs::path(k_DocStateDir) / "compiler", "cache directory");
            !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
    }
    const auto k_CacheRoot = k_CustomCache ? customCacheRoot : (root / k_DocStateDir / "compiler");
    Fs::path site;
    if (options.m_DocOut.empty())
    {
        site = (root / "build" / "doc").lexically_normal();
    }
    else
    {
        std::error_code ec;
        const auto k_AbsOut = Fs::absolute(options.m_DocOut, ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve --out path"));
        }
        site = k_AbsOut.lexically_normal();
    }
    const auto k_PlanTextRes = Cp::TryRenderSourcePlan(graph, featureSets, build.m_ProfileChain);
    if (!k_PlanTextRes)
    {
        return std::unexpected(k_PlanTextRes.error());
    }
    auto plan = Agni::Cli::PlanFile::Create(*k_PlanTextRes);
    if (!plan)
    {
        const std::string k_Code = plan.error().m_Code.empty() ? std::string("PKG0002") : plan.error().m_Code;
        report.Emit(1, k_Code, plan.error().what());
        return 1;
    }
    std::vector<std::string> command{build.m_Transport.m_Compiler.string(),
                                     "doc",
                                     entry.m_Entry.string(),
                                     "--source-plan",
                                     plan->Path().string(),
                                     "--cache-root",
                                     k_CacheRoot.string(),
                                     "--target",
                                     build.m_Selected.m_Name,
                                     "--format",
                                     "html",
                                     "--out",
                                     site.string()};
    const bool k_UseRelease =
        !build.m_ProfileChain.empty() ? (build.m_ProfileChain.back() == "release") : options.m_Build.m_Release;
    if (k_UseRelease)
    {
        command.emplace_back("--release");
    }
    const Agni::LanguageMode k_EffectiveLanguage = options.m_Build.m_LanguageMode.value_or(entry.m_LanguageMode);
    if (k_EffectiveLanguage != Agni::LanguageMode::Legacy || options.m_Build.m_LanguageMode.has_value() ||
        entry.m_LanguageModeExplicit)
    {
        command.push_back("--language=" + std::string(Agni::LanguageModeName(k_EffectiveLanguage)));
    }
    if (!options.m_Build.m_ErrorLimit.empty())
    {
        command.insert(command.end(), {"--error-limit", options.m_Build.m_ErrorLimit});
    }
    if (!options.m_PriorityFlag.empty())
    {
        command.push_back("--priority=" + options.m_PriorityFlag);
    }
    const auto k_Start = std::chrono::steady_clock::now();
    auto captured =
        Agni::TryCaptureProcess(command, SIZE_MAX, false, 0, nullptr, nullptr, &build.m_Transport.m_DiagEnvironment);
    if (!captured)
    {
        return std::unexpected(Project::Error("PKG0002", captured.error()));
    }
    report.m_Compiler = std::move(*captured);
    report.m_Phases.push_back({"compiler_doc", Agni::Cli::ElapsedMilliseconds(k_Start), std::nullopt});
    const int k_Code = report.m_Compiler->m_ExitCode;
    if (k_Code == 0 && options.m_OpenSite)
    {
        // Hand index.html to the desktop's default browser, detached (never waited
        // on).
#ifdef _WIN32
        const std::string k_Opener = "explorer.exe";
#elif defined(__APPLE__)
        const std::string k_Opener = "open";
#else
        const std::string k_Opener = "xdg-open";
#endif
        // No desktop opener: the site is written; the path is in the report.
        (void)OpenDetached(k_Opener, (site / "index.html").string());
    }
    if (k_Code == 0)
    {
        const auto k_Violations = EmitConventionViolations(build, featureSets, report);
        if (!k_Violations)
        {
            return std::unexpected(k_Violations.error());
        }
        if (*k_Violations)
        {
            return 1;
        }
    }
    report.Emit(k_Code);
    return k_Code;
}
} // namespace Agni::Cli
