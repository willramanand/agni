#include <cctype>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "cli/BenchRunner.hpp"
#include "cli/CleanCommand.hpp"
#include "cli/CliHelp.hpp"
#include "cli/CompilerTransport.hpp"
#include "cli/DocCommand.hpp"
#include "cli/FixCommand.hpp"
#include "cli/PackageCommand.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectPlan.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/ProjectRequest.hpp"
#include "cli/Relay.hpp"
#include "cli/Runner.hpp"
#include "cli/TargetDoctor.hpp"
#include "cli/TestCommand.hpp"
#include "cli/TestInputs.hpp"
#include "config.hpp"
#include "DiagnosticRender.hpp"
#include "LintPolicy.hpp"
#include "NativeTools.hpp"
#include "package/AccessPolicy.hpp"
#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/ProcessTuning.hpp"
#include "Progress.hpp"
#include "support/GeneratedSourceTree.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"
#include "Upgrade.hpp"

namespace Agni::Cli
{
namespace
{
namespace Cp = Agni::Project;
namespace Fs = std::filesystem;

struct ProjectEnvironment
{
    static auto Create(const ProjectOptions& options, ProjectReport& report)
        -> std::expected<ProjectEnvironment, Cp::Error>
    {
        if (options.m_Quiet && options.m_Verbose)
        {
            return std::unexpected(Cp::Error("PKG0001", "--quiet and --verbose cannot be combined"));
        }
        ProjectEnvironment env;
        const bool k_UseColor = Agni::ResolveColor(options.m_ColorFlag, report.m_Json);
        report.m_Style =
            Agni::ResolveDiagnosticStyle(options.m_DiagnosticStyleFlag, options.m_ColorFlag, report.m_Json);
        const auto* styleName = Agni::DiagnosticStyleName(*report.m_Style);
        report.m_Color = k_UseColor;
        report.m_Quiet = options.m_Quiet;
        if (report.m_Command != "bench" || !options.m_PriorityFlag.empty())
        {
            Agni::SetProcessPriority(Agni::ResolveProcessPriority(options.m_PriorityFlag));
        }
        // The terminal line is drawn on the console device: while a child runs,
        // this process's stderr points at the capture file (capture_process).
        const auto k_ProgressMode =
            (options.m_Quiet && options.m_ProgressFlag.empty())
                ? Agni::Progress::Mode::Off
                : Agni::Progress::Resolve(options.m_ProgressFlag, report.m_Json).value_or(Agni::Progress::Mode::Off);
        if (!Agni::Progress::Start(k_ProgressMode, k_ProgressMode == Agni::Progress::Mode::Tty))
        {
            Agni::Progress::Start(Agni::Progress::Mode::Off);
        }
        // Compiler child inherits the decision (its stderr is captured, so it
        // cannot see the terminal).
        env.m_ProgressEnvironment = {
            {"AGNI_PROGRESS", Agni::Progress::Enabled() ? "always" : "never"},
            {"AGNI_INTERNAL_PROGRESS_CONSOLE", Agni::Progress::CurrentMode() == Agni::Progress::Mode::Tty ? "1" : ""}};
        env.m_DiagEnvironment = {{"AGNI_COLOR", k_UseColor ? "always" : "never"}, {"AGNI_DIAGNOSTIC_STYLE", styleName}};
        return env;
    }

    std::vector<std::pair<std::string, std::string>> m_ProgressEnvironment;
    std::vector<std::pair<std::string, std::string>> m_DiagEnvironment;
};

void RecoverDiagnosticStyle(const ProjectRequest& invocation, ProjectReport& report)
{
    if (!report.m_Json && !report.m_Style)
    {
        // An earlier invalid option may precede the display flags. Keep this
        // recovery off the successful path and never inspect arguments after the
        // separator.
        std::string_view color;
        std::string_view style;
        for (std::size_t i = 2; i < invocation.m_Arguments.size(); ++i)
        {
            const std::string_view k_Arg(invocation.m_Arguments[i]);
            if (k_Arg == "--")
            {
                break;
            }
            if (k_Arg.starts_with("--color=") && Agni::ValidColorValue(k_Arg.substr(8)))
            {
                color = k_Arg.substr(8);
            }
            else if (k_Arg.starts_with("--diagnostic-style=") && Agni::ValidDiagnosticStyle(k_Arg.substr(19)))
            {
                style = k_Arg.substr(19);
            }
        }
        report.m_Color = Agni::ResolveColor(color, false);
        report.m_Style = Agni::ResolveDiagnosticStyle(style, color, false);
    }
}

auto SelectTarget(ProjectOptions& options, ProjectReport& report) -> std::expected<void, Cp::Error>
{
    const auto* selected = Agni::FindTarget(options.m_Build.m_Target);
    if (!selected)
    {
        return std::unexpected(Cp::Error("PKG0901", "unknown target profile: " + options.m_Build.m_Target));
    }
    report.m_Target = selected;
    const bool k_Fuzz = report.m_Command == "fuzz";
    const bool k_BenchCmd = report.m_Command == "bench";
    if (k_BenchCmd && !options.m_Bench.m_Dev && options.m_Build.m_Profile.empty())
    {
        options.m_Build.m_Release = true;
    }
    const bool k_NeedsLink =
        report.m_Command == "build" || report.m_Command == "run" || report.m_Command == "test" || k_BenchCmd || k_Fuzz;
    const bool k_NeedsExec =
        report.m_Command == "run" || (report.m_Command == "test" && !options.m_Test.m_NoRun) || k_BenchCmd || k_Fuzz;
    std::optional<TargetDoctorReport> cachedDoctor;
    auto const k_GetDoctor = [&]() -> const TargetDoctorReport&
    {
        if (!cachedDoctor)
        {
            cachedDoctor = InspectTarget(*selected, options.m_Build.m_TargetSdk, false, false);
            if (cachedDoctor->m_Provider == TargetProvider::ExternalSdk && !cachedDoctor->m_Sdk.m_Sysroot.empty())
            {
                report.m_TargetSdkSysroot = cachedDoctor->m_Sdk.m_Path / cachedDoctor->m_Sdk.m_Sysroot;
            }
        }
        return *cachedDoctor;
    };
    if (!options.m_Build.m_TargetSdk.empty())
    {
        const auto& doctor = k_GetDoctor();
        const bool k_CapOk = !k_NeedsLink
                                 ? (doctor.m_Provider == TargetProvider::ExternalSdk)
                                 : (doctor.m_Link.m_Executable || doctor.m_Link.m_Static || doctor.m_Link.m_Shared);
        if (doctor.m_Provider != TargetProvider::ExternalSdk || !k_CapOk)
        {
            const std::string k_Reason = doctor.FirstReason("link.executable");
            const auto* detail = doctor.PrimaryReasonFor("link.executable");
            return std::unexpected(
                Cp::Error("PKG0901", "target SDK for '" + options.m_Build.m_Target + "' is invalid (reason: " +
                                         (k_Reason.empty() ? std::string(k_ReasonSdkMissing) : k_Reason) + ")" +
                                         (detail && !detail->m_Detail.empty() ? ": " + detail->m_Detail : "")));
        }
        if (k_NeedsExec)
        {
            const Fs::path k_Sysroot =
                doctor.m_Sdk.m_Sysroot.empty() ? Fs::path() : doctor.m_Sdk.m_Path / doctor.m_Sdk.m_Sysroot;
            const auto k_Exec = ResolveExecutionPlan(*selected, options.m_Build.m_Runner, k_Sysroot);
            if (!k_Exec.Runnable())
            {
                return std::unexpected(Cp::Error("PKG0901", "cannot run target '" + options.m_Build.m_Target +
                                                                "' (reason: " + k_Exec.m_Reason +
                                                                "): " + k_Exec.m_Remedy));
            }
        }
    }
    if (k_NeedsLink && Agni::NativeTools::IsBundledManifestBroken())
    {
        const auto k_Mode = Agni::NativeTools::ToolchainModeName();
        if (k_Mode == "invalid")
        {
            return std::unexpected(Cp::Error(
                "PKG0901", "invalid AGNI_TOOLCHAIN_MODE value (expected 'bundled', 'system', or 'development')"));
        }
        return std::unexpected(
            Cp::Error("PKG0901", "bundled portable toolchain manifest toolchain.json is missing or invalid (reason: " +
                                     std::string(k_ReasonSdkMissing) + "); refusing fallback to system tools"));
    }
    const bool k_IsBundledDefaultTarget =
        (Agni::NativeTools::ToolchainModeName() == "bundled") &&
        (std::string_view(selected->m_Name) ==
         std::string_view(Agni::ResolveDefaultTarget(Agni::NativeTools::BundledDefaultProfile()).m_Name));
    if (k_NeedsLink && (!Agni::NativeTargetAvailable(*selected) || k_IsBundledDefaultTarget))
    {
        const auto& doctor = k_GetDoctor();
        if (doctor.m_Provider != TargetProvider::ExternalSdk ||
            !(doctor.m_Link.m_Executable || doctor.m_Link.m_Static || doctor.m_Link.m_Shared))
        {
            const std::string k_Reason = doctor.FirstReason("link.executable");
            const auto* detail = doctor.PrimaryReasonFor("link.executable");
            return std::unexpected(
                Cp::Error("PKG0901", "target '" + options.m_Build.m_Target + "' is unavailable (reason: " +
                                         (k_Reason.empty() ? std::string(k_ReasonSdkMissing) : k_Reason) + ")" +
                                         (detail && !detail->m_Detail.empty() ? ": " + detail->m_Detail : "")));
        }
        if (k_NeedsExec)
        {
            const Fs::path k_Sysroot =
                doctor.m_Sdk.m_Sysroot.empty() ? Fs::path() : doctor.m_Sdk.m_Path / doctor.m_Sdk.m_Sysroot;
            const auto k_Exec = ResolveExecutionPlan(*selected, options.m_Build.m_Runner, k_Sysroot);
            if (!k_Exec.Runnable())
            {
                return std::unexpected(Cp::Error("PKG0901", "cannot run target '" + options.m_Build.m_Target +
                                                                "' (reason: " + k_Exec.m_Reason +
                                                                "): " + k_Exec.m_Remedy));
            }
        }
    }
    if (k_NeedsExec && !options.m_Build.m_Runner.empty() && Agni::CanRunOnHost(*selected) &&
        options.m_Build.m_TargetSdk.empty())
    {
        const auto k_Exec = ResolveExecutionPlan(*selected, options.m_Build.m_Runner, {});
        if (!k_Exec.Runnable())
        {
            return std::unexpected(Cp::Error("PKG0901", "cannot run with --runner " + options.m_Build.m_Runner +
                                                            " (reason: " + k_Exec.m_Reason + "): " + k_Exec.m_Remedy));
        }
    }
    return options.ValidateForCommand(report);
}

auto CustomCacheRoot(const ProjectOptions& options) -> std::expected<Fs::path, Cp::Error>
{
    std::string effectiveCacheDir = options.m_Build.m_CacheDir;
    if (effectiveCacheDir.empty())
    {
        if (const auto k_EnvCache = Agni::TryAgniEnv("CACHE_DIR"); k_EnvCache && *k_EnvCache && !(*k_EnvCache)->empty())
        {
            effectiveCacheDir = **k_EnvCache;
        }
    }
    if (effectiveCacheDir.empty())
    {
        return Fs::path();
    }
    std::error_code ec;
    const auto k_Abs = Fs::absolute(Agni::Utf8ToPath(effectiveCacheDir), ec);
    if (ec)
    {
        return std::unexpected(Cp::Error("PKG0002", "cannot resolve cache directory path"));
    }
    return k_Abs.lexically_normal();
}

struct FuzzTarget
{
    std::string m_Target, m_Directory;
};

auto ResolveFuzzTarget(ProjectOptions& options, bool fuzz) -> std::expected<FuzzTarget, Cp::Error>
{
    FuzzTarget result;
    // Slice 5e (D518): a fuzzer build has no `main` (libFuzzer owns it) and needs
    // a target, so fuzzer sets build only through `agni fuzz`; `agni fuzz` takes
    // only fuzzer sets.
    const bool k_FuzzerFlag = options.m_Build.m_Sanitize.find("fuzzer") != std::string::npos;
    if (k_FuzzerFlag && !fuzz)
    {
        return std::unexpected(Cp::Error("PKG0001", "fuzzer sanitizer sets build only through `" +
                                                        std::string(Agni::k_ToolName) + " fuzz MODULE::FN`"));
    }
    if (fuzz && !options.m_Build.m_Sanitize.empty() && !k_FuzzerFlag)
    {
        return std::unexpected(
            Cp::Error("PKG0001", std::string(Agni::k_ToolName) + " fuzz takes --sanitize=fuzzer or address,fuzzer"));
    }
    if (fuzz)
    {
        // `<module>::<fn>` of identifier characters (it names a directory under
        // target/fuzz). The directory name spells each `::` as `.` (`:` is not a
        // Windows file name char).
        const auto& name = options.m_Positional.size() == 1 ? options.m_Positional[0] : std::string();
        for (size_t k = 0; k < name.size(); ++k)
        {
            const bool k_Scope = name.compare(k, 2, "::") == 0;
            result.m_Directory += k_Scope ? '.' : name[k];
            k += k_Scope ? 1 : 0;
        }
        bool valid = result.m_Directory.find('.') != std::string::npos && result.m_Directory.front() != '.' &&
                     result.m_Directory.back() != '.' && result.m_Directory.find("..") == std::string::npos;
        for (const char k_C : result.m_Directory)
        {
            valid = valid && (std::isalnum(static_cast<unsigned char>(k_C)) || k_C == '_' || k_C == '.');
        }
        if (!valid)
        {
            return std::unexpected(Cp::Error("PKG0001", "fuzz requires one target MODULE::FN"));
        }
        result.m_Target = name;
        options.m_Positional.clear();
    }

    return result;
}

auto InspectPolicy(const ProjectOptions& options, const ProjectReport& report) -> std::expected<int, Cp::Error>
{
    const auto k_RootRes = Cp::TryDiscover(options.m_Manifest);
    if (!k_RootRes)
    {
        return std::unexpected(k_RootRes.error());
    }
    const Fs::path& root = *k_RootRes;
    const auto k_VirtualWsRes = Cp::TryVirtualWorkspaceRoot(root);
    if (!k_VirtualWsRes)
    {
        return std::unexpected(k_VirtualWsRes.error());
    }
    const bool k_VirtualWs = *k_VirtualWsRes;
    std::error_code ec;
    Fs::path file;
    if (options.m_Positional.empty())
    {
        file = root / "agni.toml";
    }
    else
    {
        const auto k_Abs = Fs::absolute(options.m_Positional[0], ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0001", "policy source must be an existing .agni file in this "
                                                        "project"));
        }
        file = Fs::weakly_canonical(k_Abs, ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0001", "policy source must be an existing .agni file in this "
                                                        "project"));
        }
    }
    const auto k_Relative = file.lexically_relative(root);
    if (k_Relative.empty() || *k_Relative.begin() == ".." || !Fs::is_regular_file(file, ec) ||
        (!options.m_Positional.empty() && file.extension() != ".agni"))
    {
        return std::unexpected(Cp::Error("PKG0001", "policy source must be an existing .agni file in this "
                                                    "project"));
    }
    Agni::LintResolver resolver(k_VirtualWs ? Fs::path{} : root, Agni::Project::k_GeneratedSourceTree);
    const auto k_Policy = resolver.TryResolve(file);
    if (!k_Policy)
    {
        return std::unexpected(Cp::Error("PKG0001", "invalid lint policy: " + k_Policy.error()));
    }
    const auto k_Description = Agni::DescribeLintPolicy(**k_Policy, file, report.m_Json);
    if (!k_Description)
    {
        return std::unexpected(Cp::Error("PKG0001", "invalid lint policy: " + k_Description.error()));
    }
    std::cout << *k_Description;
    return 0;
}

auto RunFix(const ProjectBuild& build, const Cp::FeatureSets& featureSets, ProjectReport& report)
    -> std::expected<int, Cp::Error>
{
    const auto& options = build.m_Options;
    const auto& root = build.m_Root;
    if (!report.m_Graph)
    {
        return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
    }
    std::string fixCpu;
    std::vector<std::string> fixTargetFeatures;
    for (const auto& [k_Id, k_Package] : report.m_Graph->m_Packages)
    {
        const bool k_RootPkg = k_Id == report.m_Graph->m_Entry;
        if (!k_RootPkg && (!k_Package.m_Cpus.empty() || !k_Package.m_TargetFeatures.empty()))
        {
            return std::unexpected(Project::Error("PKG0001", "[target.*] cpu / features are root package only; "
                                                             "dependency " +
                                                                 k_Package.m_Name + " sets them"));
        }
        if (const auto k_Found = k_Package.m_Cpus.find(build.m_Selected.m_Name);
            k_RootPkg && k_Found != k_Package.m_Cpus.end())
        {
            fixCpu = k_Found->second;
        }
        if (const auto k_Found = k_Package.m_TargetFeatures.find(build.m_Selected.m_Name);
            k_RootPkg && k_Found != k_Package.m_TargetFeatures.end())
        {
            fixTargetFeatures = k_Found->second;
        }
    }
    const FixRequest k_Fixes{
        .m_Root = root,
        .m_Graph = *report.m_Graph,
        .m_FeatureSets = featureSets,
        .m_ProfileChain = build.m_ProfileChain,
        .m_CustomCacheRoot = build.m_CustomCacheRoot,
        .m_CustomCache = !build.m_CustomCacheRoot.empty(),
        .m_Selected = build.m_Selected,
        .m_Build = options.m_Build,
        .m_Cpu = fixCpu,
        .m_TargetFeatures = fixTargetFeatures,
        .m_PriorityFlag = options.m_PriorityFlag,
        .m_DiagEnvironment = build.m_Transport.m_DiagEnvironment,
    };
    if (options.m_Fix.m_HasMigrate)
    {
        return k_Fixes.RunMigration(options.m_Fix, report);
    }
    std::vector<Project::Graph> fixTestGraphs;
    Project::FeatureSets fixTestFeatureSets = featureSets;
    if (options.m_Check.m_CheckTests)
    {
        const auto k_TestFiles = CollectTestPrograms(root);
        if (!k_TestFiles.empty())
        {
            const TestPackage k_Tests(*report.m_Graph);
            k_Tests.AddFeatures(fixTestFeatureSets);
            for (const auto& file : k_TestFiles)
            {
                fixTestGraphs.push_back(k_Tests.GraphFor(file));
            }
        }
    }
    return k_Fixes.RunFix(options.m_DryRun, options.m_Fix.m_Codes, options.m_Check.m_CheckTests, fixTestGraphs,
                          fixTestFeatureSets, report);
}

auto CompileProject(const ProjectBuild& projectBuild, const Cp::FeatureSets& featureSets, bool checkOrLint,
                    ProjectReport& report) -> std::expected<int, Cp::Error>
{
    const auto& options = projectBuild.m_Options;
    const auto k_CodeRes =
        projectBuild.CompilePrimary(report, featureSets, options.m_Build.m_Output,
                                    options.m_Check.m_CheckTests ? CompileKind::UnitTests : CompileKind::Program);
    if (!k_CodeRes)
    {
        return std::unexpected(k_CodeRes.error());
    }
    int code = *k_CodeRes;
    std::string checkFailDiag;
    std::string checkFailMsg;
    if (code == 0 && checkOrLint && (options.m_Check.m_CheckTests || options.m_Check.m_LintCheck))
    {
        const auto k_TestFiles = CollectTestPrograms(projectBuild.m_Root);
        if (!k_TestFiles.empty())
        {
            if (!report.m_Graph)
            {
                return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
            }
            const TestPackage k_Tests(*report.m_Graph);
            Cp::FeatureSets testFeatureSets = featureSets;
            k_Tests.AddFeatures(testFeatureSets);
            if (!report.m_Json && report.m_Compiler)
            {
                Agni::Cli::Relay(std::cout, report.m_Compiler->m_Out);
                Agni::Cli::Relay(std::cerr, report.m_Compiler->m_Err);
                report.m_Compiler.reset();
            }
            for (const auto& file : k_TestFiles)
            {
                const auto k_TestGraph = k_Tests.GraphFor(file);
                auto resExp = projectBuild.Compile(
                    {.m_Graph = k_TestGraph, .m_ActiveFeatures = testFeatureSets, .m_Destination = {}});
                if (!resExp)
                {
                    return std::unexpected(resExp.error());
                }
                auto res = std::move(*resExp);
                const int k_TestCode = res.m_ExitCode;
                std::error_code relEc;
                const std::string k_RelPath = Fs::relative(file, projectBuild.m_Root, relEc).generic_string();
                if (!report.m_Json && res.m_Compiler)
                {
                    Agni::Cli::Relay(std::cout, res.m_Compiler->m_Out);
                    Agni::Cli::Relay(std::cerr, res.m_Compiler->m_Err);
                }
                report.m_Phases.insert(report.m_Phases.end(), std::make_move_iterator(res.m_Phases.begin()),
                                       std::make_move_iterator(res.m_Phases.end()));
                report.m_Tests.push_back({k_RelPath, k_TestCode, res.m_Compiler ? res.m_Compiler->m_Out : "", "",
                                          res.m_Compiler ? res.m_Compiler->m_Err : "",
                                          res.m_Compiler && res.m_Compiler->m_Truncated});
                if (k_TestCode != 0 && code == 0)
                {
                    code = k_TestCode;
                    checkFailDiag = "PKG0010";
                    checkFailMsg = "test check failed: " + file.filename().string();
                    if (report.m_Json && res.m_Compiler)
                    {
                        report.m_Compiler = std::move(res.m_Compiler);
                    }
                }
            }
        }
    }
    if (code == 0)
    {
        const auto k_Violations = EmitConventionViolations(projectBuild, featureSets, report);
        if (!k_Violations)
        {
            return std::unexpected(k_Violations.error());
        }
        if (*k_Violations)
        {
            return 1;
        }
    }
    report.Emit(code, checkFailDiag, checkFailMsg);
    return code;
}

auto Execute(const ProjectRequest& invocation, const ProjectEnvironment& environment, const ProjectOptions& options,
             const ProjectPlan& plan, const Fs::path& customCacheRoot, const FuzzTarget& fuzz,
             const std::string& testFilter, bool checkOrLint, ProjectReport& report) -> std::expected<int, Cp::Error>
{
    const auto& featureSets = plan.m_FeatureSets;
    const auto& root = plan.m_Root;
    const auto& profileChain = plan.m_ProfileChain;
    std::mutex verboseMu;
    const CompilerTransport k_Transport{
        .m_Compiler = plan.m_Compiler,
        .m_Started = invocation.m_Started,
        .m_ProgressEnvironment = environment.m_ProgressEnvironment,
        .m_DiagEnvironment = environment.m_DiagEnvironment,
        .m_DaemonFlag = options.m_Build.m_DaemonFlag,
        .m_Verbose = options.m_Verbose && !report.m_Json,
        .m_ExplainCache = options.m_Build.m_ExplainCache,
        .m_VerboseMu = verboseMu,
    };
    if (!report.m_Graph)
    {
        return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
    }
    const ProjectBuild k_ProjectBuild{
        .m_Options = options,
        .m_PackageGraph = *report.m_Graph,
        .m_Command = report.m_Command,
        .m_Json = report.m_Json,
        .m_Checking = checkOrLint || plan.m_LibraryBuild,
        .m_StrictBuild = plan.m_StrictBuild,
        .m_Root = root,
        .m_CustomCacheRoot = customCacheRoot,
        .m_EffectiveBuildRoot = plan.m_EffectiveBuildRoot,
        .m_EffectiveCopyTo = plan.m_EffectiveCopyTo,
        .m_ProfileChain = profileChain,
        .m_Selected = *report.m_Target,
        .m_ProjectLinks = plan.m_ProjectLinks,
        .m_CsBuild = plan.m_CsBuild,
        .m_InteropLibraries = plan.m_InteropLibraries,
        .m_InteropLibraryDirs = plan.m_InteropLibraryDirs,
        .m_InteropArchives = plan.m_InteropArchives,
        .m_Integration = plan.m_Integration ? &*plan.m_Integration : nullptr,
        .m_FuzzDirectory = fuzz.m_Directory,
        .m_FuzzTarget = fuzz.m_Target,
        .m_Transport = k_Transport,
    };
    if (report.m_Command == "doc")
    {
        return RunDocCommand(k_ProjectBuild, featureSets, report);
    }
    if (report.m_Command == "test")
    {
        return RunTestCommand(report, k_ProjectBuild, featureSets, testFilter);
    }
    if (report.m_Command == "bench")
    {
        return RunBenchmarks(report, k_ProjectBuild, featureSets, testFilter);
    }
    if (report.m_Command == "fix")
    {
        return RunFix(k_ProjectBuild, featureSets, report);
    }
    return CompileProject(k_ProjectBuild, featureSets, checkOrLint, report);
}
} // namespace

auto ExtractUpgradeStageDir(std::span<const char* const> arguments, std::vector<const char*>& filtered,
                            bool& hasStageDir, std::string& stageDir) -> std::expected<void, Cp::Error>
{
    constexpr std::string_view k_ValueOptions[] = {
        "--ab",
        "--add",
        "--api-url",
        "--borrow-work-scale",
        "--branch",
        "--build-dir",
        "--cache-dir",
        "--cache-root",
        "--cases",
        "--code",
        "--copy-to",
        "--coverage-format",
        "--coverage-out",
        "--diagnostics-json",
        "--diagnostics-version",
        "--diff",
        "--emit",
        "--emit-dir",
        "--error-limit",
        "--exclude",
        "--exclude-tag",
        "--expected-sha256",
        "--features",
        "--format",
        "--git",
        "--impact-report",
        "--language",
        "--manifest-path",
        "--max-ratio",
        "--migrate",
        "--no-shared-dep",
        "--out",
        "--package",
        "--path",
        "--pgo-generate",
        "--pgo-use",
        "--profile",
        "--reason",
        "--registry",
        "--remove",
        "--replay",
        "--repo",
        "--rev",
        "--runner",
        "--save",
        "--seed",
        "--shard",
        "--shared-dep",
        "--subdir",
        "--tag",
        "--target",
        "--target-sdk",
        "--test-jobs",
        "--timings",
        "--version",
        "-j",
        "-o",
    };
    filtered.clear();
    filtered.reserve(arguments.size());
    hasStageDir = false;
    stageDir.clear();
    for (std::size_t i = 0; i < arguments.size(); ++i)
    {
        if (i < 2)
        {
            filtered.push_back(arguments[i]);
            continue;
        }
        const std::string_view k_Arg(arguments[i]);
        if (k_Arg == "--")
        {
            for (; i < arguments.size(); ++i)
            {
                filtered.push_back(arguments[i]);
            }
            break;
        }
        if (k_Arg == "--stage-dir")
        {
            if (i + 1 >= arguments.size() || std::string_view(arguments[i + 1]).empty())
            {
                return std::unexpected(Cp::Error("PKG0001", "--stage-dir takes a directory path"));
            }
            hasStageDir = true;
            stageDir = arguments[++i];
            continue;
        }
        if (k_Arg.starts_with("--stage-dir="))
        {
            const std::string_view k_Val = k_Arg.substr(12);
            if (k_Val.empty())
            {
                return std::unexpected(Cp::Error("PKG0001", "--stage-dir takes a directory path"));
            }
            hasStageDir = true;
            stageDir = std::string(k_Val);
            continue;
        }
        filtered.push_back(arguments[i]);
        for (const auto k_Opt : k_ValueOptions)
        {
            if (k_Arg == k_Opt)
            {
                if (i + 1 < arguments.size())
                {
                    filtered.push_back(arguments[++i]);
                }
                break;
            }
        }
    }
    return {};
}

auto RunUpgradeStaged(const ProjectOptions& options, ProjectReport& report, const std::string& stageDir)
    -> std::expected<void, Cp::Error>
{
    if (!options.m_Positional.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", report.m_Command + " takes no positional arguments"));
    }
    if (options.m_Git.m_HasVersion && options.m_Git.m_Version.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "--version takes a version string (e.g. 0.5.0 or v0.5.0)"));
    }
    if (options.m_Upgrade.m_HasRepo && options.m_Upgrade.m_Repo.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "--repo takes owner/repo"));
    }
    if (options.m_Upgrade.m_HasApiUrl && options.m_Upgrade.m_ApiUrl.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "--api-url takes a URL"));
    }
    if (options.m_Upgrade.m_HasExpectedSha256 && options.m_Upgrade.m_ExpectedSha256.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "--expected-sha256 takes a 64-character hex SHA-256 digest"));
    }
    Cp::UpgradeOptions opts;
    opts.m_CheckOnly = options.m_Upgrade.m_Check;
    opts.m_Force = options.m_Upgrade.m_Force;
    opts.m_Quiet = report.m_Quiet;
    opts.m_Verbose = options.m_Verbose;
    opts.m_Json = report.m_Json;
    opts.m_Version = options.m_Git.m_Version;
    opts.m_Repo = options.m_Upgrade.m_Repo;
    opts.m_ApiUrl = options.m_Upgrade.m_ApiUrl;
    opts.m_StageDir = stageDir;
    opts.m_ExpectedSha256 = options.m_Upgrade.m_ExpectedSha256;
    auto res = Cp::RunUpgrade(opts);
    if (!res)
    {
        return std::unexpected(res.error());
    }
    if (!report.m_Json && !report.m_Quiet)
    {
        if (res->m_CheckOnly)
        {
            if (res->m_UpdateAvailable)
            {
                std::cout << "Update available: " << res->m_CurrentVersion << " -> " << res->m_TargetVersion << " ("
                          << res->m_AssetName << ")\n";
            }
            else if (!opts.m_Version.empty() && res->m_TargetVersion != res->m_CurrentVersion)
            {
                std::cout << "Release " << res->m_TargetVersion << " is available (current: " << res->m_CurrentVersion
                          << ", asset: " << res->m_AssetName << ")\n";
            }
            else
            {
                std::cout << Agni::k_ToolName << " " << res->m_CurrentVersion
                          << " is already up to date (latest: " << res->m_TargetVersion << ")\n";
            }
        }
        else if (res->m_IsPortable && !res->m_StagedExecutable.empty())
        {
            std::cout << "Staged " << Agni::k_ToolName << " " << res->m_TargetVersion << " at "
                      << res->m_StagedExecutable << "\n";
            if (!res->m_ActivationInstructions.empty())
            {
                std::cout << res->m_ActivationInstructions << "\n";
            }
        }
        else if (!res->m_Upgraded)
        {
            std::cout << Agni::k_ToolName << " " << res->m_CurrentVersion
                      << " is already up to date (use --force to reinstall)\n";
        }
        else
        {
            std::cout << "Upgraded " << Agni::k_ToolName << " from " << res->m_CurrentVersion << " to "
                      << res->m_TargetVersion << " in " << res->m_InstallRoot << "\n";
        }
    }
    report.m_UpgradeResult = std::move(*res);
    return {};
}

auto RunProject(const ProjectRequest& invocation) -> int
{
    const Agni::Progress::Session k_ProgressSession; // every exit clears the progress line
    ProjectReport report;
    report.m_Command = invocation.Command();
    report.m_Json = invocation.WantsJson();
    if (report.m_Command == "target")
    {
        const std::string_view k_Sub =
            invocation.m_Arguments.size() > 2 ? std::string_view(invocation.m_Arguments[2]) : std::string_view();
        if (k_Sub == "list")
        {
            return RunTargetListCommand(invocation.m_Arguments);
        }
        if (k_Sub == "add")
        {
            return RunTargetAddCommand(invocation.m_Arguments);
        }
        if (k_Sub == "remove")
        {
            return RunTargetRemoveCommand(invocation.m_Arguments);
        }
        return RunTargetCommand(invocation.m_Arguments);
    }
    const bool k_CheckOrLint = report.m_Command == "check" || report.m_Command == "lint";
    const auto k_EmitError = [&](const Cp::Error& error)
    {
        RecoverDiagnosticStyle(invocation, report);
        const std::string k_Code = error.m_Code.empty() ? std::string("PKG0002") : error.m_Code;
        report.Emit(1, k_Code, error.what());
        return 1;
    };
    std::vector<const char*> filteredUpgradeArgs;
    bool hasStageDir = false;
    std::string stageDir;
    ProjectRequest parseRequest = invocation;
    if (report.m_Command == "upgrade")
    {
        if (const auto k_StageOk =
                ExtractUpgradeStageDir(invocation.m_Arguments, filteredUpgradeArgs, hasStageDir, stageDir);
            !k_StageOk)
        {
            return k_EmitError(k_StageOk.error());
        }
        if (hasStageDir)
        {
            parseRequest.m_Arguments = filteredUpgradeArgs;
        }
    }
    auto optionsRes = ProjectOptions::Parse(parseRequest, report);
    if (!optionsRes)
    {
        return k_EmitError(optionsRes.error());
    }
    ProjectOptions options = std::move(*optionsRes);
    report.m_IncludeFixes = options.m_Check.m_IncludeFixes;
    if (report.m_Command == "help" || report.m_Command == "--help" || report.m_Command == "-h")
    {
        Agni::PrintCliHelp(report.m_Json ? "never" : options.m_ColorFlag);
        return 0;
    }
    auto envRes = ProjectEnvironment::Create(options, report);
    if (!envRes)
    {
        return k_EmitError(envRes.error());
    }
    const ProjectEnvironment k_Environment = std::move(*envRes);
    if (report.m_Command == "--version")
    {
        std::cout << "agni " AGNI_COMPILER_VERSION "\n";
        return 0;
    }
    if (const auto k_Ok = SelectTarget(options, report); !k_Ok)
    {
        return k_EmitError(k_Ok.error());
    }
    auto cacheRes = CustomCacheRoot(options);
    if (!cacheRes)
    {
        return k_EmitError(cacheRes.error());
    }
    const auto k_CustomCacheRoot = std::move(*cacheRes);
    auto fuzzRes = ResolveFuzzTarget(options, report.m_Command == "fuzz");
    if (!fuzzRes)
    {
        return k_EmitError(fuzzRes.error());
    }
    const auto k_Fuzz = std::move(*fuzzRes);
    if (hasStageDir)
    {
        if (const auto k_StagedOk = RunUpgradeStaged(options, report, stageDir); !k_StagedOk)
        {
            return k_EmitError(k_StagedOk.error());
        }
        report.Emit(0);
        return 0;
    }
    const auto k_PkgRes = RunPackageCommand(options, report);
    if (!k_PkgRes)
    {
        return k_EmitError(k_PkgRes.error());
    }
    if (*k_PkgRes)
    {
        return 0;
    }
    if (report.m_Command == "clean")
    {
        if (!options.m_Positional.empty())
        {
            return k_EmitError(Cp::Error("PKG0001", "clean takes no positional arguments"));
        }
        const auto k_CleanRes = RunCleanCommand(options.m_Manifest, options.m_Build.m_BuildDir, report);
        if (!k_CleanRes)
        {
            return k_EmitError(k_CleanRes.error());
        }
        return *k_CleanRes;
    }
    static const std::set<std::string> k_GraphCommands = {"fetch", "check", "lint", "fix", "build", "run",
                                                          "test",  "bench", "plan", "doc", "fuzz",  "access"};
    if (report.m_Command == "bind-c" && !options.m_Vendor)
    {
        return k_EmitError(Cp::Error("PKG0001", std::string(Agni::k_ToolName) + " bind-c project mode is " +
                                                    std::string(Agni::k_ToolName) + " bind-c --vendor"));
    }
    // L3 (D639): `agni test [FILTER]` runs the tests whose name contains
    // FILTER.
    std::string testFilter;
    if ((report.m_Command == "test" || report.m_Command == "bench") && options.m_Positional.size() == 1)
    {
        testFilter = options.m_Positional[0];
        options.m_Positional.clear();
    }
    if (options.m_Check.m_InspectPolicy && options.m_Positional.size() <= 1)
    {
        const auto k_PolicyRes = InspectPolicy(options, report);
        if (!k_PolicyRes)
        {
            return k_EmitError(k_PolicyRes.error());
        }
        return *k_PolicyRes;
    }
    if ((!k_GraphCommands.contains(report.m_Command) && !options.m_Vendor) || !options.m_Positional.empty())
    {
        report.m_SuggestUsage = true;
        return k_EmitError(Cp::Error("PKG0901", "command is not implemented; consult " + std::string(Agni::k_ToolName) +
                                                    " capabilities"));
    }
    auto planRes = ProjectPlan::Create(options, report, k_CustomCacheRoot, k_CheckOrLint);
    if (!planRes)
    {
        return k_EmitError(planRes.error());
    }
    const ProjectPlan k_Plan = std::move(*planRes);
    // I07: `agni access` reporting/diffing and pre-cache/pre-launch policy enforcement.
    if (report.m_Graph)
    {
        const std::string k_ProfileName = options.m_Build.m_Release ? "release" : "dev";
        const std::string k_TargetName = report.m_Target ? report.m_Target->m_Name : std::string("host");
        if (report.m_Command == "access")
        {
            auto polRes = Cp::LoadAccessPolicyIfPresent(k_Plan.m_Root);
            if (!polRes)
            {
                return k_EmitError(polRes.error());
            }
            const auto k_AccessReport =
                Cp::AnalyzeGraphAccess(*report.m_Graph, k_TargetName, k_ProfileName, *polRes ? &**polRes : nullptr);
            if (!options.m_AccessDiff.empty())
            {
                const auto k_PrevRead =
                    Agni::ReadBounded(options.m_AccessDiff, size_t{16} * size_t{1024} * size_t{1024});
                if (k_PrevRead.m_Status != Agni::BoundedRead::Status::Ok)
                {
                    return k_EmitError(
                        Cp::Error("PKG0950", "cannot read previous access report: " + options.m_AccessDiff.string()));
                }
                const auto k_DiffRes = Cp::DiffAccessReportJson(k_PrevRead.m_Text, k_AccessReport);
                if (!k_DiffRes)
                {
                    return k_EmitError(k_DiffRes.error());
                }
                Agni::Progress::Stop();
                std::cout << (report.m_Json ? Cp::FormatAccessDiffJson(*k_DiffRes)
                                            : Cp::FormatAccessDiffText(*k_DiffRes));
                std::cout.flush();
                return 0;
            }
            Agni::Progress::Stop();
            std::cout << (report.m_Json ? Cp::FormatAccessReportJson(k_AccessReport)
                                        : Cp::FormatAccessReportText(k_AccessReport));
            std::cout.flush();
            return k_AccessReport.m_EnforcedFailure ? 1 : 0;
        }
        if (report.m_Command == "check" || report.m_Command == "lint" || report.m_Command == "build" ||
            report.m_Command == "run" || report.m_Command == "test" || report.m_Command == "bench")
        {
            auto polRes = Cp::LoadAccessPolicyIfPresent(k_Plan.m_Root);
            if (!polRes)
            {
                return k_EmitError(polRes.error());
            }
            if (*polRes)
            {
                const auto k_AccessReport =
                    Cp::AnalyzeGraphAccess(*report.m_Graph, k_TargetName, k_ProfileName, &**polRes);
                if (k_AccessReport.m_EnforcedFailure && !k_AccessReport.m_Violations.empty())
                {
                    const auto& v = k_AccessReport.m_Violations.front();
                    std::string chain;
                    for (size_t i = 0; i < v.m_Path.size(); ++i)
                    {
                        if (i > 0)
                        {
                            chain += " -> ";
                        }
                        chain += v.m_Path[i];
                    }
                    return k_EmitError(Cp::Error("PKG0951", "access policy denied: " + chain + " requests " +
                                                                v.m_Category + " in " + v.m_Scope + " scope (" +
                                                                v.m_Reason + "); " + v.m_Remediation));
                }
                if (!k_AccessReport.m_Violations.empty() && !report.m_Json)
                {
                    std::cerr << Agni::k_ToolName << ": note: agni-access.toml (mode=report) found "
                              << k_AccessReport.m_Violations.size() << " ungranted access(es)\n";
                }
            }
        }
    }
    if (k_Plan.m_Action == ProjectAction::Complete)
    {
        report.Emit(0);
        return 0;
    }
    const auto k_ExecRes = Execute(invocation, k_Environment, options, k_Plan, k_CustomCacheRoot, k_Fuzz, testFilter,
                                   k_CheckOrLint, report);
    if (!k_ExecRes)
    {
        return k_EmitError(k_ExecRes.error());
    }
    return *k_ExecRes;
}
} // namespace Agni::Cli
