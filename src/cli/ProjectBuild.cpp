#include "cli/ProjectBuild.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <expected>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "base/Digest.hpp"
#include "CSource.hpp"
#include "cli/CompilerInputs.hpp"
#include "cli/CompilerTransport.hpp"
#include "cli/ProductPublication.hpp"
#include "cli/ProgramRun.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "CompilerIdentity.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "driver/CheckCache.hpp"
#include "driver/IdentityRecord.hpp"
#include "model/LanguageMode.hpp"
#include "modules/SourcePlan.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/ProcessTuning.hpp"
#include "platform/Subprocess.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"
#include "support/Fingerprint.hpp"
#include "support/count/ParseCount.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;
namespace
{
auto DetailTimingsPathIfEnabled(const Fs::path& timingsPath) -> std::optional<Fs::path>
{
    if (timingsPath.empty())
    {
        return std::nullopt;
    }
    const auto k_DetailEnv = Agni::TryEnvironmentValue("AGNI_INTERNAL_TIMINGS_DETAIL");
    if (!k_DetailEnv || !*k_DetailEnv || **k_DetailEnv != "1")
    {
        return std::nullopt;
    }
    Fs::path detailPath = timingsPath;
    detailPath += ".detail.json";
    return detailPath;
}

auto TryReserveExclusiveEmptyFile(const Fs::path& path, bool& alreadyExists) -> bool
{
    alreadyExists = false;
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        const DWORD k_Err = GetLastError();
        alreadyExists = (k_Err == ERROR_FILE_EXISTS || k_Err == ERROR_ALREADY_EXISTS);
        return false;
    }
    return CloseHandle(file) != 0;
#else
    int file = -1;
    do
    {
        file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    } while (file < 0 && errno == EINTR);
    if (file < 0)
    {
        alreadyExists = (errno == EEXIST);
        return false;
    }
    return ::close(file) == 0;
#endif
}

auto TryReserveTimingsPair(const Fs::path& cacheRoot) -> std::expected<std::pair<Fs::path, Fs::path>, Project::Error>
{
    std::error_code dirEc;
    Fs::create_directories(cacheRoot, dirEc);
    if (dirEc)
    {
        return std::unexpected(
            Project::Error("PKG0002", "cannot create cache directory for timings: " + dirEc.message()));
    }
    static std::atomic<uint64_t> timingsSeq{0};
    const uint64_t k_Pid = Agni::NativeProcessId();
    std::random_device random;
    for (std::size_t attempt = 0; attempt < 32; ++attempt)
    {
        const uint64_t k_Seq = timingsSeq.fetch_add(1, std::memory_order_relaxed);
        const Fs::path k_Main = cacheRoot / (".timings-phase-" + std::to_string(k_Pid) + "-" + std::to_string(k_Seq) +
                                             "-" + std::to_string(random()) + ".json");
        const Fs::path k_Detail(k_Main.string() + ".detail.json");
        bool mainExists = false;
        if (!TryReserveExclusiveEmptyFile(k_Main, mainExists))
        {
            if (mainExists)
            {
                continue;
            }
            return std::unexpected(
                Project::Error("PKG0002", "cannot reserve timings scratch file: " + k_Main.string()));
        }
        bool detailExists = false;
        if (!TryReserveExclusiveEmptyFile(k_Detail, detailExists))
        {
            std::error_code rmEc;
            Fs::remove(k_Main, rmEc);
            if (detailExists)
            {
                continue;
            }
            return std::unexpected(
                Project::Error("PKG0002", "cannot reserve timings detail scratch file: " + k_Detail.string()));
        }
        return std::pair<Fs::path, Fs::path>{k_Main, k_Detail};
    }
    return std::unexpected(Project::Error("PKG0002", "cannot reserve unique timings scratch files"));
}

// D70: run the compiler cache check in the project driver (src/noop.hpp).
// A hit returns the same report without starting a compiler request.
// The compiler handles misses and undecided cases. Test-only:
// AGNI_INTERNAL_NOOP=spawn always spawns (the parity tests compare both
// decisions).
struct InProcessHit
{
    Agni::ProcessOutput m_Output;
    Fs::path m_Executable;
};

// Local to one compilation. Cache probes and generated compiler arguments
// consume the same resolved options, paths and link inputs.
struct BuildPlan
{
    const ProjectBuild& m_Build;
    CompileTask m_Task;
    const ProjectOptions& m_Options = m_Build.m_Options;
    const Project::Package& m_Entry = m_Task.m_Graph.m_Packages.at(m_Task.m_Graph.m_Entry);
    bool m_Fuzz = m_Build.m_Command == "fuzz";
    ProductPublication m_Publication;

    std::string m_PlanText;
    Fs::path m_CacheRoot, m_ReportPath;
    std::string m_LibraryKind, m_Header;
    std::string m_DebugLevel, m_LtoMode, m_EffectiveLto, m_SanitizeSet, m_SanitizeKey;
    int m_Opt = 0;
    int m_DefaultOpt = 0;
    std::vector<std::string> m_TestModules;
    std::vector<std::string> m_LinkLibraries, m_LinkLibraryDirs, m_LinkArchives;
    std::string m_Cpu;
    std::vector<std::string> m_TargetFeatures;
    bool m_EffectiveDevSharedDeps = false;
    std::vector<std::string> m_SharedDepPackages;
    bool m_NoopMissed = false;
    bool m_CheckCacheMissed = false;
    std::string m_NoopExplain;

    BuildPlan(const ProjectBuild& session, CompileTask job)
        : m_Build(session), m_Task(std::move(job)),
          m_Publication{.m_Graph = m_Task.m_Graph,
                        .m_Root = m_Build.m_Root,
                        .m_CopyTo = {},
                        .m_Integration = m_Build.m_Checking ? nullptr : m_Build.m_Integration,
                        .m_Verbose = m_Build.m_Transport.m_Verbose,
                        .m_VerboseMu = m_Build.m_Transport.m_VerboseMu}
    {
    }
    [[nodiscard]]
    auto Prepare() -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto PrepareOutputs() -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto ResolveProfile() -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto ResolveLinks() -> std::expected<void, Project::Error>;
    auto CheckCachedBuild(const std::string& option, const std::string& backendKey) -> std::optional<InProcessHit>;
    auto CheckCachedCheck(const std::string& option, const std::string& backendKey, bool panicGated)
        -> std::optional<InProcessHit>;
    [[nodiscard]]
    auto ProbeCache(CompileResult& out) -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto InvokeCompiler(CompileResult& out) -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto PublishAndRun(CompileResult& out) const -> std::expected<void, Project::Error>;
};

auto BuildPlan::Prepare() -> std::expected<void, Project::Error>
{
    if (m_Build.m_CustomCacheRoot.empty())
    {
        if (const auto k_Ok =
                Agni::TryRequireNoLinks(m_Build.m_Root, Fs::path(".agni") / "compiler", "cache directory");
            !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
    }
    auto planTextRes = Project::TryRenderSourcePlan(m_Task.m_Graph, m_Task.m_ActiveFeatures, m_Build.m_ProfileChain);
    if (!planTextRes)
    {
        return std::unexpected(planTextRes.error());
    }
    m_PlanText = std::move(*planTextRes);
    m_CacheRoot =
        !m_Build.m_CustomCacheRoot.empty() ? m_Build.m_CustomCacheRoot : (m_Build.m_Root / ".agni" / "compiler");

    if ((m_Build.m_Command == "build" || m_Build.m_Command == "run") && !m_Build.m_Checking && !m_Fuzz &&
        m_Task.m_Kind == CompileKind::Program && !m_Task.m_SkipRun)
    {
        m_Publication.m_CopyTo = m_Build.m_EffectiveCopyTo;
    }
    if (const auto k_Ok = PrepareOutputs(); !k_Ok)
    {
        return k_Ok;
    }
    if (const auto k_Ok = ResolveProfile(); !k_Ok)
    {
        return k_Ok;
    }
    return ResolveLinks();
}

auto BuildPlan::PrepareOutputs() -> std::expected<void, Project::Error>
{
    // Parallel `tests/*.agni` runs share project settings; never pass a shared
    // timings path across `agni test` workers.
    std::error_code ec;
    if (!m_Options.m_Build.m_Timings.empty() && m_Build.m_Command != "test")
    {
        const auto k_AbsTimings = Fs::absolute(m_Options.m_Build.m_Timings, ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve --timings path"));
        }
        m_ReportPath = k_AbsTimings;
        if (const auto k_Ok = m_Publication.GuardMetadata(m_ReportPath, "timings report"); !k_Ok)
        {
            return k_Ok;
        }
    }
    // RF2.a2: the root's `[lib]` kind on `agni build` (never the test/bench
    // runners).
    const bool k_HasDylibEmit = std::find(m_Options.m_Build.m_EmitKinds.begin(), m_Options.m_Build.m_EmitKinds.end(),
                                          "dylib") != m_Options.m_Build.m_EmitKinds.end();
    if (m_Options.m_Build.m_HotReload && m_Options.m_Build.m_Release)
    {
        return std::unexpected(
            Project::Error("PKG0001", "--hot-reload is dev-only and cannot be built with --release"));
    }
    m_LibraryKind =
        m_Build.m_Command == "build" && m_Task.m_Kind == CompileKind::Program ? m_Entry.m_LibKind : std::string();
    if (m_LibraryKind == "static" && (m_Options.m_Build.m_HotReload || k_HasDylibEmit))
    {
        return std::unexpected(
            Project::Error("PKG0001", "--hot-reload / --emit=dylib cannot be combined with [lib] kind = \"static\""));
    }
    if (m_LibraryKind.empty() && m_Task.m_Kind == CompileKind::Program &&
        ((m_Build.m_Command == "build" && m_Options.m_Build.m_HotReload) || k_HasDylibEmit))
    {
        m_LibraryKind = "reloadable";
    }
    if (m_LibraryKind == "reloadable" && m_Options.m_Build.m_Release &&
        !(k_HasDylibEmit && !m_Options.m_Build.m_HotReload))
    {
        return std::unexpected(Project::Error("PKG0001", "[lib] kind = \"reloadable\" is dev-only and cannot be built "
                                                         "with --release"));
    }
    const bool k_WindowsTarget = std::string_view(m_Build.m_Selected.m_Os) == "windows";
    const bool k_MacosTarget = std::string_view(m_Build.m_Selected.m_Os) == "macos";
    // RF2.b1: `[lib] header` (inside the package, project.cpp) ->
    // `--emit-header`.
    if (!m_LibraryKind.empty() && !m_Entry.m_LibHeader.empty())
    {
        const auto k_AbsHdr = Fs::absolute(m_Entry.m_LibHeader, ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve [lib] header path"));
        }
        m_Header = k_AbsHdr.lexically_normal().string();
        if (const auto k_Ok = m_Publication.GuardMetadata(m_Header, "C header"); !k_Ok)
        {
            return k_Ok;
        }
    }
    if (!m_Build.m_Checking)
    {
        const std::string_view k_TargetExeSuffix = k_WindowsTarget ? ".exe" : "";
        const bool k_IsForeignTarget = std::string_view(m_Build.m_Selected.m_Name) !=
                                       Agni::ResolveDefaultTarget(Agni::NativeTools::BundledDefaultProfile()).m_Name;
        const Fs::path k_TargetBuildRoot = k_IsForeignTarget
                                               ? (m_Build.m_EffectiveBuildRoot / m_Build.m_Selected.m_Name)
                                               : m_Build.m_EffectiveBuildRoot;
        if (m_Task.m_Destination.empty() && !m_LibraryKind.empty())
        {
            const auto& stem = m_Entry.m_LibName.empty() ? m_Entry.m_Name : m_Entry.m_LibName;
            const bool k_Shared = m_LibraryKind == "shared" || m_LibraryKind == "reloadable";
            m_Task.m_Destination = k_TargetBuildRoot /
                                   (m_Build.m_ProfileChain.empty() ? (m_Options.m_Build.m_Release ? "release" : "dev")
                                                                   : m_Build.m_ProfileChain.front()) /
                                   ((k_WindowsTarget ? "" : "lib") + stem +
                                    (k_WindowsTarget ? (k_Shared ? ".dll" : ".lib")
                                     : k_MacosTarget ? (k_Shared ? ".dylib" : ".a")
                                                     : (k_Shared ? ".so" : ".a")));
        }
        else if (m_Task.m_Destination.empty() && m_Fuzz)
        {
            m_Task.m_Destination = k_TargetBuildRoot / (m_Options.m_Build.m_Release ? "fuzz-release" : "fuzz-dev") /
                                   (m_Build.m_FuzzDirectory + std::string(k_TargetExeSuffix));
        }
        else if (m_Task.m_Destination.empty())
        {
            // H5.3a slice 2: a custom profile builds into its own directory.
            m_Task.m_Destination = k_TargetBuildRoot /
                                   (m_Build.m_ProfileChain.empty() ? (m_Options.m_Build.m_Release ? "release" : "dev")
                                                                   : m_Build.m_ProfileChain.front()) /
                                   (m_Entry.m_Name + std::string(k_TargetExeSuffix));
        }
        const auto k_AbsDest = Fs::absolute(m_Task.m_Destination, ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve output path"));
        }
        m_Task.m_Destination = k_AbsDest.lexically_normal();
        // Default (and test) products under state dir: refuse a planted link there
        // before compiler creates, locks or replaces anything through it.
        const auto k_Inside = m_Task.m_Destination.lexically_relative(m_Build.m_Root);
        if (!k_Inside.empty() && *k_Inside.begin() == ".agni")
        {
            if (const auto k_Ok =
                    Agni::TryRequireNoLinks(m_Build.m_Root, k_Inside.parent_path(), "build output directory");
                !k_Ok)
            {
                return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
            }
        }
        if (const auto k_Ok = m_Publication.GuardMetadata(m_Task.m_Destination, "output"); !k_Ok)
        {
            return k_Ok;
        }
        if (!m_Task.m_Destination.parent_path().empty())
        {
            Fs::create_directories(m_Task.m_Destination.parent_path(), ec);
            if (ec)
            {
                return std::unexpected(Project::Error("PKG0002", "cannot create output directory: " + ec.message()));
            }
        }
    }
    return m_Publication.Preflight(m_Task.m_Destination);
}

auto BuildPlan::ResolveProfile() -> std::expected<void, Project::Error>
{
    // H1.3a: the flag wins, else the root package's profile, else the profile
    // default: dev = full, release = none (D79, flipped at H1.4 once the budgets
    // held: D298).
    const auto& profiles = m_Build.m_PackageGraph.m_Packages.at(m_Build.m_PackageGraph.m_Entry);
    const auto& manifestDebug = m_Options.m_Build.m_Release ? profiles.m_DebugRelease : profiles.m_DebugDev;
    m_DebugLevel = !m_Options.m_Build.m_Debug.empty() ? m_Options.m_Build.m_Debug
                   : !manifestDebug.empty()           ? manifestDebug
                   : m_Options.m_Build.m_Release      ? "none"
                   : m_Build.m_Command == "test"      ? "lines"
                                                      : "full";
    // P2 a6 (D-P2.35): the same order for the optimization level: flag, else the
    // profile's opt-level, else dev 0 / release 2. The default forwards nothing
    // (the compiler command line stays as before a6); `check` never forwards it.
    const int k_ManifestOpt = m_Options.m_Build.m_Release ? profiles.m_OptLevelRelease : profiles.m_OptLevelDev;
    m_DefaultOpt = m_Options.m_Build.m_Release ? 2 : 0;
    m_Opt = !m_Options.m_Build.m_OptLevel.empty() ? m_Options.m_Build.m_OptLevel[0] - '0'
            : k_ManifestOpt >= 0                  ? k_ManifestOpt
                                                  : m_DefaultOpt;
    const auto& manifestLto = m_Options.m_Build.m_Release ? profiles.m_LtoRelease : profiles.m_LtoDev;
    m_LtoMode = !m_Options.m_Build.m_Lto.empty() ? m_Options.m_Build.m_Lto : !manifestLto.empty() ? manifestLto : "off";
    if (!m_Build.m_Checking && m_LtoMode == "thin" && !m_Build.m_Json && !m_Options.m_Quiet)
    {
        const std::lock_guard<std::mutex> k_Lock(m_Build.m_Transport.m_VerboseMu);
        const Agni::Progress::Hold k_QuietProgress;
        std::cerr << "warning: lto \"thin\" runs full LTO (alias for \"full\" until true "
                     "ThinLTO ships)\n";
    }
    m_EffectiveLto = ((m_LtoMode == "full" || m_LtoMode == "thin") && m_Opt >= 1) ? "full" : std::string();
    // H1.5 slice 5c: the same order for the sanitizer set; default off. `check`
    // never forwards it (agni check: E0005), like a manifest debug level (D505).
    const auto& manifestSanitize = m_Options.m_Build.m_Release ? profiles.m_SanitizeRelease : profiles.m_SanitizeDev;
    m_SanitizeSet = !m_Options.m_Build.m_Sanitize.empty() ? m_Options.m_Build.m_Sanitize : manifestSanitize;
    if (m_SanitizeSet == "none" || m_Build.m_Checking)
    {
        m_SanitizeSet.clear();
    }
    // Slice 5e (D518): `agni fuzz` = flag, else a fuzzer profile set, else
    // address,fuzzer; a profile fuzzer set never reaches build / run / test.
    const bool k_FuzzerSet = m_SanitizeSet.find("fuzzer") != std::string::npos;
    if (m_Fuzz && !k_FuzzerSet)
    {
        m_SanitizeSet = "address,fuzzer";
    }
    else if (!m_Fuzz && k_FuzzerSet)
    {
        return std::unexpected(Project::Error("PKG0001", "fuzzer sanitizer sets build only through `" +
                                                             std::string(Agni::k_ToolName) + " fuzz MODULE::FN`"));
    }
    // The key the compiler derives for a fuzzer build (D516), for the in-process
    // no-op check.
    m_SanitizeKey = m_Fuzz ? m_SanitizeSet + " target=" + m_Build.m_FuzzTarget : m_SanitizeSet;
    if (m_Task.m_Kind != CompileKind::Program)
    {
        const std::string k_Tag = m_Task.m_Kind == CompileKind::Benchmarks ? "bench" : "test";
        m_SanitizeKey += m_SanitizeKey.empty() ? k_Tag : " " + k_Tag;
        // Modules nothing imports still run their tests/benches: the compiler loads
        // each as well.
        auto names = TestModuleNames(m_Entry);
        if (!names)
        {
            return std::unexpected(names.error());
        }
        m_TestModules = std::move(*names);
        if (!m_TestModules.empty())
        {
            std::string joined;
            for (const auto& name : m_TestModules)
            {
                joined += name + '\n';
            }
            m_SanitizeKey += ":" + Agni::Fingerprint(joined).substr(0, 16);
        }
    }
    return {};
}

auto BuildPlan::ResolveLinks() -> std::expected<void, Project::Error>
{
    // R6a.8 (D988): every package's `[target.<selected>] libraries`, each name
    // once, go to the compiler as `--link-lib=`; the list keys objects, no-op
    // manifest and link (as the compiler keys it), so editing it rebuilds.
    // `check` links nothing. CI.2: project_links (resolved once below the graph,
    // before any compiler process) splits them into system names and confined
    // project library files.
    if (!m_Build.m_Checking)
    {
        m_LinkLibraries = m_Build.m_ProjectLinks.m_System;
        for (const auto& library : m_Build.m_CsBuild.m_LinkLibraries)
        {
            if (std::find(m_LinkLibraries.begin(), m_LinkLibraries.end(), library) == m_LinkLibraries.end())
            {
                m_LinkLibraries.push_back(library);
            }
        }
        for (const auto& library : m_Build.m_InteropLibraries)
        {
            if (std::find(m_LinkLibraries.begin(), m_LinkLibraries.end(), library) == m_LinkLibraries.end())
            {
                m_LinkLibraries.push_back(library);
            }
        }
        if (m_LinkLibraries.size() > Agni::k_MaxLinkLibraries)
        {
            return std::unexpected(Project::Error("PKG0001", "the package graph names more than " +
                                                                 std::to_string(Agni::k_MaxLinkLibraries) +
                                                                 " libraries for target " + m_Build.m_Selected.m_Name));
        }
        if (const auto k_Key = Agni::LinkLibrariesKey(m_LinkLibraries); !k_Key.empty())
        {
            m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + k_Key;
        }
        for (const auto& dir : m_Build.m_InteropLibraryDirs)
        {
            const std::string k_S = dir.string();
            if (std::find(m_LinkLibraryDirs.begin(), m_LinkLibraryDirs.end(), k_S) == m_LinkLibraryDirs.end())
            {
                m_LinkLibraryDirs.push_back(k_S);
            }
        }
        if (m_LinkLibraryDirs.size() > Agni::k_MaxLinkLibraries)
        {
            return std::unexpected(Project::Error(
                "PKG0001", "the package graph names more than " + std::to_string(Agni::k_MaxLinkLibraries) +
                               " library search directories for target " + m_Build.m_Selected.m_Name));
        }
    }
    if (!m_Build.m_Checking)
    {
        for (const auto& archive : m_Build.m_CsBuild.m_Archives)
        {
            m_LinkArchives.push_back(archive.string());
        }
        // CI.2 (D-CI2-1): a project library goes on the link line as its canonical
        // path, the file resolve_link_inputs confined and digested; the compiler
        // keys its bytes (link identity + no-op manifest), so a rebuilt library
        // relinks.
        for (const auto& library : m_Build.m_ProjectLinks.m_Files)
        {
            m_LinkArchives.push_back(library.m_File.string());
        }
        for (const auto& archive : m_Build.m_InteropArchives)
        {
            const std::string k_S = archive.string();
            if (std::find(m_LinkArchives.begin(), m_LinkArchives.end(), k_S) == m_LinkArchives.end())
            {
                m_LinkArchives.push_back(k_S);
            }
        }
        if (m_LinkArchives.size() > Agni::k_MaxLinkArchives)
        {
            return std::unexpected(Project::Error("PKG0001", "more than " + std::to_string(Agni::k_MaxLinkArchives) +
                                                                 " [c-source] archives and project libraries to link"));
        }
    }
    // H5.2 (D-H5.3): the root package's `[target.<selected>] cpu` / `features`
    // only.
    for (const auto& [k_Id, k_Package] : m_Build.m_PackageGraph.m_Packages)
    {
        const bool k_RootPkg = k_Id == m_Build.m_PackageGraph.m_Entry;
        if (!k_RootPkg && (!k_Package.m_Cpus.empty() || !k_Package.m_TargetFeatures.empty()))
        {
            return std::unexpected(Project::Error("PKG0001", "[target.*] cpu / features are root package only; "
                                                             "dependency " +
                                                                 k_Package.m_Name + " sets them"));
        }
        if (const auto k_Found = k_Package.m_Cpus.find(m_Build.m_Selected.m_Name);
            k_RootPkg && k_Found != k_Package.m_Cpus.end())
        {
            m_Cpu = k_Found->second;
        }
        if (const auto k_Found = k_Package.m_TargetFeatures.find(m_Build.m_Selected.m_Name);
            k_RootPkg && k_Found != k_Package.m_TargetFeatures.end())
        {
            m_TargetFeatures = k_Found->second;
        }
    }
    // H5.2: the driver and compiler share CPU and feature keys (H5.3a slice 2:
    // profiles + features travel in the plan, keyed per unit by
    // condition_inputs).
    if (const auto k_Key = Agni::TargetConfigKey(Agni::MakeBuildConfig(
            m_Build.m_Selected, {}, m_Options.m_Build.m_Release, {}, {}, false, m_Cpu, m_TargetFeatures));
        !k_Key.empty())
    {
        m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + k_Key;
    }
    // RF2.a2: use the standalone `--lib` cache key (its side products:
    // library_products_missing).
    if (!m_LibraryKind.empty())
    {
        m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + Agni::LibraryKey(m_LibraryKind, m_Header);
    }
    const bool k_HasDylibEmit = std::find(m_Options.m_Build.m_EmitKinds.begin(), m_Options.m_Build.m_EmitKinds.end(),
                                          "dylib") != m_Options.m_Build.m_EmitKinds.end();
    if (m_Options.m_Build.m_HotReload || k_HasDylibEmit)
    {
        m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + std::string("hot-reload");
    }
    if (m_Options.m_Build.m_Coverage)
    {
        m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + std::string("coverage");
    }
    const Agni::LanguageMode k_EffectiveLanguage = m_Options.m_Build.m_LanguageMode.value_or(m_Entry.m_LanguageMode);
    if (k_EffectiveLanguage != Agni::LanguageMode::Legacy)
    {
        if (!m_SanitizeKey.empty())
        {
            m_SanitizeKey += ' ';
        }
        m_SanitizeKey += "language=";
        m_SanitizeKey += Agni::LanguageModeName(k_EffectiveLanguage);
    }
    return {};
}
auto BuildPlan::CheckCachedBuild(const std::string& option, const std::string& backendKey)
    -> std::optional<InProcessHit>
{
    m_NoopMissed = false;
    m_NoopExplain.clear();
    if (Agni::TryEnvironmentValue("AGNI_INTERNAL_NOOP").value_or(std::nullopt) == std::optional<std::string>("spawn"))
    {
        return std::nullopt;
    }
    Agni::NoopRequest request;
    request.m_Toolchain = Agni::MakeNoopToolchain(m_Build.m_Transport.m_Compiler, Agni::k_CompilerBuildId);
    // As the compiler derives them from `build <entry> --source-plan P
    // --cache-root C -o D`.
    std::error_code ec;
    const auto k_AbsEntry = Fs::absolute(m_Entry.m_Entry, ec);
    if (ec)
    {
        return std::nullopt;
    }
    request.m_SourcePath = k_AbsEntry.lexically_normal().string();
    request.m_ModuleRoot = Fs::path(request.m_SourcePath).parent_path();
    const auto k_AbsOutput = Fs::absolute(m_Task.m_Destination, ec);
    if (ec)
    {
        return std::nullopt;
    }
    request.m_RequestedOutput = k_AbsOutput.lexically_normal();
    request.m_CacheRoot = m_CacheRoot;
    request.m_TimingsPath = m_ReportPath;
    Agni::Source diagnostics{"<source plan>", "", {}};
    const std::unique_ptr<Agni::SourcePlan> k_Plan = Agni::TryReadSourcePlan(diagnostics, "inputs.toml", &m_PlanText);
    if (!k_Plan)
    {
        return std::nullopt;
    }
    request.m_SourcePlan = k_Plan.get();
    request.m_Target = &m_Build.m_Selected;
    request.m_Option = option;
    request.m_Debug = m_DebugLevel;
    request.m_Sanitize = m_SanitizeKey;
    request.m_UnsafeChecks = m_Options.m_Build.m_Release ? "off" : "on";
    request.m_Library = m_LibraryKind;
    request.m_Header = m_Header;
    request.m_LinkArchives = m_LinkArchives;
    // C++ linkage has its own manifest field. The compiler omits it from
    // the sanitizer key used to locate the manifest and runtime sidecar.
    request.m_LinkCpp = m_Build.m_CsBuild.m_UsedCpp;
    request.m_Lto = m_EffectiveLto;
    request.m_Backend = backendKey;
    request.m_DevSharedDeps = m_EffectiveDevSharedDeps;
    request.m_SharedDepPackages = m_SharedDepPackages;
    request.m_TestFilter = m_Task.m_TestFilter;
    request.m_Cpu = m_Cpu;
    request.m_TargetFeatures = m_TargetFeatures;
    request.m_RelocationModel = "pic";
    request.m_CodeModel = "default";
    request.m_Pic = true;
    request.m_RuntimeAbi = "1";
    request.m_RuntimeVariant = Agni::ResolveRuntimeVariantKey(option, false, m_SanitizeKey);
    request.m_SdkRoot = m_Options.m_Build.m_TargetSdk;
    request.m_SearchRoots = m_LinkLibraryDirs;
    request.m_LinkFlags = m_LinkLibraries;
    const auto& jobs = m_Options.m_Build.m_Jobs;
    const auto& borrowScale = m_Options.m_Build.m_BorrowScale;
    request.m_Jobs = jobs.empty() ? 0 : Agni::ParseCount(jobs).value_or(0);
    if (!borrowScale.empty())
    {
        const auto k_Scale = Agni::ParseCount(borrowScale);
        if (!k_Scale)
        {
            return std::nullopt;
        }
        request.m_BorrowWorkScale = *k_Scale;
    }
    if (!Agni::NoopAllowed(request))
    {
        return std::nullopt;
    }
    Agni::Timings timings;
    timings.m_Origin = m_Build.m_Transport.m_Started; // P2 a0: a hit's total_ms covers the driver too
    std::optional<Agni::Digest> secret;
    std::optional<Agni::BoundedRead> entryRead;
    const auto k_Hit = Agni::CheckNoop(request, timings, secret, entryRead,
                                       m_Options.m_Build.m_ExplainCache ? &m_NoopExplain : nullptr);
    timings.RecordReason("check_eligibility", "non_check");
    timings.RecordReason("noop_outcome", k_Hit ? "hit" : "miss");
    if (!k_Hit)
    {
        m_NoopMissed = true;
        return std::nullopt;
    }
    if (!m_ReportPath.empty())
    {
        const bool k_LlvmLoaded = Agni::NativeTools::IsLlvmMapped();
        if (const auto k_Written = Agni::TryWriteWholeFile(m_ReportPath, timings.Json(k_LlvmLoaded)); !k_Written)
        {
            return std::nullopt;
        }
        if (const auto k_Detail = timings.WriteCompanionDetail(m_ReportPath, k_LlvmLoaded); !k_Detail)
        {
            return std::nullopt;
        }
    }
    auto [out, err] = Agni::NoopHitReport(request, m_Build.m_Json, m_Build.m_Selected.m_Name, k_Hit->m_Output,
                                          m_Options.m_Diagnostics.value_or(Agni::DiagnosticVersion::V11));
    if (m_Options.m_Build.m_ExplainCache && !m_NoopExplain.empty())
    {
        err += m_NoopExplain;
    }
#ifdef _WIN32
    // The compiler writes its report through text-mode stdout / stderr:
    // captured, lines end CRLF.
    for (auto* text : {&out, &err})
    {
        std::string translated;
        for (const char k_C : *text)
        {
            if (k_C == '\n')
            {
                translated += '\r';
            }
            translated += k_C;
        }
        *text = std::move(translated);
    }
#endif
    return InProcessHit{{0, std::move(out), std::move(err)}, k_Hit->m_Output};
}

auto BuildPlan::CheckCachedCheck(const std::string& option, const std::string& backendKey, bool panicGated)
    -> std::optional<InProcessHit>
{
    m_NoopMissed = false;
    m_CheckCacheMissed = false;
    m_NoopExplain.clear();
    if (!m_Options.m_Build.m_ErrorLimit.empty())
    {
        return std::nullopt;
    }
    if (Agni::TryEnvironmentValue("AGNI_INTERNAL_NOOP").value_or(std::nullopt) == std::optional<std::string>("spawn"))
    {
        return std::nullopt;
    }
    if (Agni::ParseCheckCacheMode() != Agni::CheckCacheMode::Use)
    {
        return std::nullopt;
    }
    Agni::CheckCacheRequest request;
    request.m_Noop.m_Toolchain = Agni::MakeNoopToolchain(m_Build.m_Transport.m_Compiler, Agni::k_CompilerBuildId);
    std::error_code ec;
    const auto k_AbsEntry = Fs::absolute(m_Entry.m_Entry, ec);
    if (ec)
    {
        return std::nullopt;
    }
    request.m_Noop.m_SourcePath = k_AbsEntry.lexically_normal().string();
    request.m_Noop.m_ModuleRoot = Fs::path(request.m_Noop.m_SourcePath).parent_path();
    request.m_Noop.m_CacheRoot = m_CacheRoot;
    request.m_Noop.m_TimingsPath = m_ReportPath;
    Agni::Source diagnostics{"<source plan>", "", {}};
    const std::unique_ptr<Agni::SourcePlan> k_Plan = Agni::TryReadSourcePlan(diagnostics, "inputs.toml", &m_PlanText);
    if (!k_Plan)
    {
        return std::nullopt;
    }
    request.m_Noop.m_SourcePlan = k_Plan.get();
    request.m_Noop.m_Target = &m_Build.m_Selected;
    request.m_Noop.m_Option = option;
    request.m_Noop.m_Debug = "none";
    request.m_Noop.m_Sanitize = m_SanitizeKey;
    request.m_Noop.m_UnsafeChecks = m_Options.m_Build.m_Release ? "off" : "on";
    request.m_Noop.m_Library = {};
    request.m_Noop.m_Header = {};
    request.m_Noop.m_LinkCpp = false;
    request.m_Noop.m_Lto = {};
    request.m_Noop.m_Backend = backendKey;
    request.m_Noop.m_DevSharedDeps = false;
    request.m_Noop.m_Jobs = 0;
    request.m_Noop.m_Cpu = m_Cpu;
    request.m_Noop.m_TargetFeatures = m_TargetFeatures;
    request.m_Noop.m_RelocationModel = "pic";
    request.m_Noop.m_CodeModel = "default";
    request.m_Noop.m_Pic = true;
    request.m_Noop.m_RuntimeAbi = "1";
    request.m_Noop.m_RuntimeVariant = Agni::ResolveRuntimeVariantKey(option, false, m_SanitizeKey);
    request.m_Noop.m_SdkRoot = m_Options.m_Build.m_TargetSdk;
    const auto& borrowScale = m_Options.m_Build.m_BorrowScale;
    if (!borrowScale.empty())
    {
        const auto k_Scale = Agni::ParseCount(borrowScale);
        if (!k_Scale)
        {
            return std::nullopt;
        }
        request.m_Noop.m_BorrowWorkScale = *k_Scale;
    }
    request.m_LanguageMode = m_Options.m_Build.m_LanguageMode.value_or(m_Entry.m_LanguageMode);
    request.m_DenyWarnings = m_Options.m_Check.m_DenyWarnings;
    request.m_StrictBuild = m_Build.m_StrictBuild;
    request.m_LintCheck = m_Options.m_Check.m_LintCheck;
    request.m_DocCheck = m_Options.m_Check.m_DocCheck;
    request.m_CheckConventions = m_Options.m_Check.m_CheckConventions;
    request.m_DocCommand = false;
    request.m_HasModels = false;
    request.m_HasLayout = false;
    request.m_HasPanicGate = panicGated;
    request.m_HasEmitDeps = false;
    request.m_HasTestModules = m_Task.m_Kind != CompileKind::Program || !m_TestModules.empty();
    request.m_NoIncremental = m_Options.m_Build.m_NoIncremental;
    request.m_VerifyIncremental = m_Options.m_Build.m_VerifyIncremental;
    request.m_ExplainCache = m_Options.m_Build.m_ExplainCache;
    request.m_Json = m_Build.m_Json;
    request.m_TargetName = m_Build.m_Selected.m_Name;
    request.m_DiagnosticVersion = m_Options.m_Diagnostics.value_or(Agni::DiagnosticVersion::V11);
    if (!Agni::CheckCacheAllowed(request))
    {
        return std::nullopt;
    }
    Agni::Timings timings;
    timings.m_Origin = m_Build.m_Transport.m_Started;
    auto probe = Agni::ProbeCheckCache(request, timings);
    m_NoopExplain = std::move(probe.m_Explain);
    if (!probe.m_Hit)
    {
        m_CheckCacheMissed = true;
        return std::nullopt;
    }
    if (const auto k_DetailPath = DetailTimingsPathIfEnabled(m_ReportPath))
    {
        bool detailConflict = false;
        for (const auto& [k_Id, k_Package] : k_Plan->m_Packages)
        {
            (void)k_Id;
            if (!k_Package.m_Entry.empty() && Agni::SamePath(*k_DetailPath, k_Package.m_Entry))
            {
                detailConflict = true;
                break;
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
                    if (file.m_Size == k_DestSize && Agni::SamePath(*k_DetailPath, file.m_Path))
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
            // Fall through to the compiler so it refuses before writing either report.
            return std::nullopt;
        }
    }
    timings.m_Hit = true;
    if (!m_ReportPath.empty())
    {
        const bool k_LlvmLoaded = Agni::NativeTools::IsLlvmMapped();
        if (const auto k_Written = Agni::TryWriteWholeFile(m_ReportPath, timings.Json(k_LlvmLoaded)); !k_Written)
        {
            return std::nullopt;
        }
        if (const auto k_Detail = timings.WriteCompanionDetail(m_ReportPath, k_LlvmLoaded); !k_Detail)
        {
            return std::nullopt;
        }
    }
    auto out = probe.m_Hit->m_Stdout;
    auto err = probe.m_Hit->m_Stderr;
    if (m_Options.m_Build.m_ExplainCache && !m_NoopExplain.empty())
    {
        err += m_NoopExplain;
    }
#ifdef _WIN32
    for (auto* text : {&out, &err})
    {
        std::string translated;
        for (const char k_C : *text)
        {
            if (k_C == '\n')
            {
                translated += '\r';
            }
            translated += k_C;
        }
        *text = std::move(translated);
    }
#endif
    return InProcessHit{{0, std::move(out), std::move(err)}, {}};
}

auto BuildPlan::ProbeCache(CompileResult& out) -> std::expected<void, Project::Error>
{
    // D70: the no-op check the compiler would run first, run here: a hit spawns
    // no compiler. RF2.d.5: a gated build never takes the fast path (the compiler
    // refuses it too): the previous, ungated build never ran the gate.
    const bool k_PanicGated =
        m_Task.m_Kind == CompileKind::Program && !m_Fuzz &&
        !(m_Options.m_Build.m_DenyPanicFrom.empty() ? m_Entry.m_LibDenyPanicFrom : m_Options.m_Build.m_DenyPanicFrom)
             .empty();
    if (m_Options.m_Verbose && !m_Build.m_Json)
    {
        const std::lock_guard<std::mutex> k_Lock(m_Build.m_Transport.m_VerboseMu);
        const Agni::Progress::Hold k_QuietProgress;
        const auto& effectiveProfile = m_Build.m_ProfileChain.empty()
                                           ? std::string(m_Options.m_Build.m_Release ? "release" : "dev")
                                           : m_Build.m_ProfileChain.front();
        std::cerr << '[' << Agni::k_ToolName << "] target=" << m_Build.m_Selected.m_Name
                  << " profile=" << effectiveProfile << " opt=" << m_Opt << " debug=" << m_DebugLevel
                  << " lto=" << m_LtoMode << '\n';
    }
    const auto k_PhaseStart = std::chrono::steady_clock::now();
    const std::string k_EffectiveBackendArg =
        !m_Options.m_Build.m_Backend.empty() ? m_Options.m_Build.m_Backend : Agni::BackendFromEnvironment();
    if (k_EffectiveBackendArg != "auto" && k_EffectiveBackendArg != "fast" && k_EffectiveBackendArg != "llvm")
    {
        return std::unexpected(Project::Error("PKG0001", "--backend takes auto, fast or llvm"));
    }
    const bool k_ForceLlvmEmit = m_Options.m_Build.m_Coverage || m_Options.m_Build.m_HotReload ||
                                 std::find(m_Options.m_Build.m_EmitKinds.begin(), m_Options.m_Build.m_EmitKinds.end(),
                                           "llvm-ir") != m_Options.m_Build.m_EmitKinds.end() ||
                                 std::find(m_Options.m_Build.m_EmitKinds.begin(), m_Options.m_Build.m_EmitKinds.end(),
                                           "asm") != m_Options.m_Build.m_EmitKinds.end() ||
                                 std::find(m_Options.m_Build.m_EmitKinds.begin(), m_Options.m_Build.m_EmitKinds.end(),
                                           "dylib") != m_Options.m_Build.m_EmitKinds.end();
    const std::string k_EffectiveBackendKey =
        Agni::ResolveBackendKey(k_EffectiveBackendArg, Agni::OptOption(m_Opt), m_DebugLevel, !m_SanitizeSet.empty(),
                                m_LibraryKind, m_Build.m_Selected, k_ForceLlvmEmit);
    m_EffectiveDevSharedDeps = Agni::ResolveDevSharedDeps(m_Options.m_Build.m_DevSharedDepsFlag, m_Opt, m_LibraryKind,
                                                          m_SanitizeSet, m_Options.m_Build.m_NoIncremental,
                                                          m_Options.m_Build.m_VerifyIncremental, m_Build.m_Selected);
    m_SharedDepPackages.clear();
    if (!m_Build.m_Checking && (!m_Options.m_Build.m_SharedDeps.empty() || !m_Options.m_Build.m_NoSharedDeps.empty() ||
                                m_EffectiveDevSharedDeps))
    {
        std::map<std::string, std::string> nameToPkgId;
        for (const auto& [k_Id, k_Pkg] : m_Task.m_Graph.m_Packages)
        {
            if (k_Id != m_Task.m_Graph.m_Entry)
            {
                nameToPkgId.emplace(k_Pkg.m_Name, k_Id);
            }
        }
        for (const auto& [k_Alias, k_TargetId] : m_Entry.m_Dependencies)
        {
            nameToPkgId[k_Alias] = k_TargetId;
        }
        std::set<std::string> cliInclude;
        for (const auto& name : m_Options.m_Build.m_SharedDeps)
        {
            const auto k_It = nameToPkgId.find(name);
            if (k_It == nameToPkgId.end())
            {
                return std::unexpected(Project::Error("PKG0001", "unknown dependency for --shared-dep: " + name));
            }
            cliInclude.insert(k_It->second);
        }
        std::set<std::string> cliExclude;
        for (const auto& name : m_Options.m_Build.m_NoSharedDeps)
        {
            const auto k_It = nameToPkgId.find(name);
            if (k_It == nameToPkgId.end())
            {
                return std::unexpected(Project::Error("PKG0001", "unknown dependency for --no-shared-dep: " + name));
            }
            cliExclude.insert(k_It->second);
        }
        if (m_EffectiveDevSharedDeps)
        {
            std::map<std::string, bool> manifestChoice;
            for (const auto& [k_Alias, k_Req] : m_Entry.m_Requirements)
            {
                if (k_Req.m_Shared.has_value())
                {
                    if (const auto k_DepIt = m_Entry.m_Dependencies.find(k_Alias);
                        k_DepIt != m_Entry.m_Dependencies.end())
                    {
                        manifestChoice[k_DepIt->second] = *k_Req.m_Shared;
                    }
                }
            }
            const bool k_DefaultShareDeps = (m_Opt == 1);
            for (const auto& [k_Id, k_Pkg] : m_Task.m_Graph.m_Packages)
            {
                (void)k_Pkg;
                if (k_Id == m_Task.m_Graph.m_Entry)
                {
                    continue;
                }
                bool share = k_DefaultShareDeps;
                if (const auto k_ManIt = manifestChoice.find(k_Id); k_ManIt != manifestChoice.end())
                {
                    share = k_ManIt->second;
                }
                if (cliInclude.contains(k_Id))
                {
                    share = true;
                }
                if (cliExclude.contains(k_Id))
                {
                    share = false;
                }
                if (share)
                {
                    m_SharedDepPackages.push_back(k_Id);
                }
            }
            std::sort(m_SharedDepPackages.begin(), m_SharedDepPackages.end());
            m_SharedDepPackages.erase(std::unique(m_SharedDepPackages.begin(), m_SharedDepPackages.end()),
                                      m_SharedDepPackages.end());
        }
    }
    const bool k_PgoActive = !m_Options.m_Build.m_PgoGenerate.empty() || !m_Options.m_Build.m_PgoUse.empty();
    const bool k_BypassCache = !m_Options.m_Build.m_EmitKinds.empty() || m_Options.m_Build.m_HotReload ||
                               m_Options.m_Build.m_Coverage || m_Options.m_Check.m_IncludeFixes;
    if (m_Build.m_Checking && !m_Build.m_StrictBuild && !k_PanicGated && !m_Options.m_Build.m_NoIncremental &&
        !m_Options.m_Build.m_VerifyIncremental && !k_BypassCache &&
        Agni::CompilerHasIdentity(m_Build.m_Transport.m_Compiler, Agni::k_CompilerBuildId))
    {
        if (Agni::ParseCheckCacheMode() == Agni::CheckCacheMode::Use)
        {
            const std::string k_CheckOption = Agni::OptOption(m_Options.m_Build.m_Release ? 2 : 0);
            const std::string k_CheckBackend = Agni::ResolveBackendKey(Agni::BackendFromEnvironment(), k_CheckOption,
                                                                       "none", false, {}, m_Build.m_Selected, false);
            if (auto hit = CheckCachedCheck(k_CheckOption, k_CheckBackend, k_PanicGated);
                hit && Agni::CompilerHasIdentity(m_Build.m_Transport.m_Compiler, Agni::k_CompilerBuildId))
            {
                out.m_Compiler = std::move(hit->m_Output);
                out.m_Phases.push_back({"check_manifest", ElapsedMilliseconds(k_PhaseStart), true});
                return {};
            }
        }
    }
    else if (!m_Build.m_Checking && !m_Build.m_StrictBuild && !k_PanicGated && !m_Options.m_Build.m_NoIncremental &&
             !m_Options.m_Build.m_VerifyIncremental && !k_PgoActive && !k_BypassCache &&
             Agni::CompilerHasIdentity(m_Build.m_Transport.m_Compiler, Agni::k_CompilerBuildId))
    {
        if (auto hit = CheckCachedBuild(Agni::OptOption(m_Opt), k_EffectiveBackendKey);
            hit && Agni::CompilerHasIdentity(m_Build.m_Transport.m_Compiler, Agni::k_CompilerBuildId))
        {
            out.m_Compiler = std::move(hit->m_Output);
            out.m_Phases.push_back({"input_manifest", ElapsedMilliseconds(k_PhaseStart), true});
            m_Task.m_Destination = hit->m_Executable;
            if (m_Options.m_Verbose && !m_Build.m_Json)
            {
                const std::lock_guard<std::mutex> k_Lock(m_Build.m_Transport.m_VerboseMu);
                const Agni::Progress::Hold k_QuietProgress;
                std::cerr << '[' << Agni::k_ToolName << "] cache hit (no-op): " << m_Task.m_Destination.string()
                          << '\n';
            }
        }
    }
    else if (m_Options.m_Build.m_ExplainCache && !m_Build.m_Checking)
    {
        m_NoopExplain = m_Options.m_Build.m_NoIncremental ? "[cache] noop skipped: --no-incremental\n"
                        : k_PgoActive ? "[cache] noop skipped: PGO enabled\n"
                                      : "[cache] noop skipped: fast path disabled by build options\n";
    }
    return {};
}

auto BuildPlan::InvokeCompiler(CompileResult& out) -> std::expected<void, Project::Error>
{
    auto plan = PlanFile::Create(m_PlanText);
    if (!plan)
    {
        return std::unexpected(plan.error());
    }
    std::optional<PlanFile> moduleList;
    std::vector<std::string> command{m_Build.m_Transport.m_Compiler.string(),
                                     m_Build.m_Checking ? "check" : "build",
                                     m_Entry.m_Entry.string(),
                                     "--source-plan",
                                     plan->Path().string(),
                                     "--cache-root",
                                     m_CacheRoot.string(),
                                     "--target",
                                     m_Build.m_Selected.m_Name};
    if (!m_Options.m_Build.m_TargetSdk.empty())
    {
        command.push_back("--target-sdk=" + m_Options.m_Build.m_TargetSdk);
    }
    const Agni::LanguageMode k_EffectiveLanguage = m_Options.m_Build.m_LanguageMode.value_or(m_Entry.m_LanguageMode);
    if (k_EffectiveLanguage != Agni::LanguageMode::Legacy || m_Options.m_Build.m_LanguageMode.has_value() ||
        m_Entry.m_LanguageModeExplicit)
    {
        command.push_back("--language=" + std::string(Agni::LanguageModeName(k_EffectiveLanguage)));
    }
    if (m_Build.m_Json)
    {
        command.insert(command.end(), {"--format", "json"});
        if (m_Options.m_Diagnostics)
        {
            command.insert(command.end(), {"--diagnostics-version",
                                           *m_Options.m_Diagnostics == Agni::DiagnosticVersion::V12 ? "1.2" : "1.1"});
        }
    }
    if (m_Build.m_StrictBuild)
    {
        command.emplace_back("--strict-build");
    }
    if (m_Build.m_Checking && m_Options.m_Check.m_LintCheck)
    {
        command.emplace_back("--lint");
    }
    if (m_Build.m_Checking && m_Options.m_Check.m_DenyWarnings)
    {
        command.emplace_back("--deny-warnings");
    }
    if (m_Build.m_Checking && m_Options.m_Check.m_DocCheck)
    {
        command.emplace_back("--doc-check");
    }
    if (m_Options.m_Verbose && !m_Build.m_Json)
    {
        command.emplace_back("--verbose");
    }
    if (m_Options.m_Build.m_Release)
    {
        command.emplace_back("--release");
    }
    const bool k_CheckWithEmit = m_Build.m_Checking && !m_Options.m_Build.m_EmitKinds.empty();
    const bool k_HasDylibEmit = std::find(m_Options.m_Build.m_EmitKinds.begin(), m_Options.m_Build.m_EmitKinds.end(),
                                          "dylib") != m_Options.m_Build.m_EmitKinds.end();
    if (m_Options.m_Check.m_IncludeFixes)
    {
        command.emplace_back("--include-fixes");
    }
    if (!m_Options.m_Build.m_EmitKinds.empty())
    {
        std::string joined;
        for (const auto& kind : m_Options.m_Build.m_EmitKinds)
        {
            if (!joined.empty())
            {
                joined.push_back(',');
            }
            joined += kind;
        }
        command.push_back("--emit=" + joined);
    }
    if (!m_Options.m_Build.m_EmitDir.empty())
    {
        std::error_code ec;
        const auto k_AbsEmitDir = Fs::absolute(m_Options.m_Build.m_EmitDir, ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve --emit-dir path"));
        }
        command.push_back("--emit-dir=" + k_AbsEmitDir.lexically_normal().string());
    }
    if (m_Options.m_Build.m_EmitStdout)
    {
        command.emplace_back("--emit-stdout");
    }
    if (m_Options.m_Build.m_HotReload && !m_Build.m_Checking)
    {
        command.emplace_back("--hot-reload");
    }
    if (m_Options.m_Build.m_Coverage && !m_Build.m_Checking)
    {
        command.emplace_back("--coverage");
    }
    if (m_Opt != m_DefaultOpt && (!m_Build.m_Checking || k_CheckWithEmit))
    {
        command.push_back("--opt-level=" + std::to_string(m_Opt));
    }
    if (!m_EffectiveLto.empty() && (!m_Build.m_Checking || k_CheckWithEmit))
    {
        command.push_back("--lto=" + m_EffectiveLto);
    }
    if (!m_Options.m_Build.m_PgoGenerate.empty() && !m_Build.m_Checking)
    {
        std::error_code ec;
        const auto k_Abs = Fs::absolute(m_Options.m_Build.m_PgoGenerate, ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve --pgo-generate path"));
        }
        command.push_back("--pgo-generate=" + k_Abs.lexically_normal().string());
    }
    else if (!m_Options.m_Build.m_PgoUse.empty() && !m_Build.m_Checking)
    {
        std::error_code ec;
        const auto k_Abs = Fs::absolute(m_Options.m_Build.m_PgoUse, ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve --pgo-use path"));
        }
        command.push_back("--pgo-use=" + k_Abs.lexically_normal().string());
    }
    if (!m_Options.m_Build.m_Backend.empty() && !m_Build.m_Checking)
    {
        command.push_back("--backend=" + m_Options.m_Build.m_Backend);
    }
    if (m_Options.m_Build.m_DevSharedDepsFlag.has_value() && !m_Build.m_Checking)
    {
        command.emplace_back(*m_Options.m_Build.m_DevSharedDepsFlag ? "--dev-shared-deps" : "--no-dev-shared-deps");
    }
    if (!m_Build.m_Checking)
    {
        for (const auto& pkgId : m_SharedDepPackages)
        {
            command.push_back("--shared-dep-pkg=" + pkgId);
        }
    }
    if (m_Task.m_Kind == CompileKind::UnitTests && !m_Task.m_TestFilter.empty())
    {
        command.push_back("--test-filter=" + m_Task.m_TestFilter);
    }
    if (!m_Cpu.empty())
    {
        command.push_back("--cpu=" + m_Cpu); // H5.2
    }
    for (const auto& change : m_TargetFeatures)
    {
        command.push_back("--target-feature=" + change);
    }
    // Debug off forwards nothing: the compiler command line stays as before H1.3.
    // The option gate rejects `check --debug`, but a manifest `[profile.dev]
    // debug` still reaches this branch on `agni check`, which rejects --debug
    // (E0005).
    if (m_DebugLevel != "none" && (!m_Build.m_Checking || k_CheckWithEmit))
    {
        command.push_back("--debug=" + m_DebugLevel);
    }
    // Sanitize off forwards nothing (the compiler command line stays as before
    // 5c).
    if (!m_SanitizeSet.empty())
    {
        command.push_back("--sanitize=" + m_SanitizeSet);
    }
    for (const auto& library : m_LinkLibraries)
    {
        command.push_back("--link-lib=" + library); // R6a.8
    }
    for (const auto& dir : m_LinkLibraryDirs)
    {
        command.push_back("--link-dir=" + dir);
    }
    for (const auto& archive : m_LinkArchives)
    {
        command.push_back("--link-archive=" + archive); // VG G3a
    }
    if (!m_Build.m_Checking && m_Build.m_CsBuild.m_UsedCpp)
    {
        command.emplace_back("--link-cpp"); // VG G3b
    }
    if (m_Fuzz)
    {
        command.push_back("--fuzz-target=" + m_Build.m_FuzzTarget);
    }
    // RF2.d.5 (F-040): the panic gate, flags first, else the root's [lib] fields.
    if (m_Task.m_Kind == CompileKind::Program && !m_Fuzz)
    {
        const bool k_Flags = !m_Options.m_Build.m_DenyPanicFrom.empty();
        const auto& entries = k_Flags ? m_Options.m_Build.m_DenyPanicFrom : m_Entry.m_LibDenyPanicFrom;
        if (!entries.empty())
        {
            std::string listed;
            for (const auto& symbol : entries)
            {
                listed += (listed.empty() ? "" : ",") + symbol;
            }
            command.push_back("--deny-panic-from=" + listed);
            const auto& allowlist = k_Flags ? m_Options.m_Build.m_PanicAllowlist : m_Entry.m_LibPanicAllowlist;
            if (!allowlist.empty())
            {
                command.push_back("--panic-allowlist=" + allowlist.string());
            }
        }
    }
    if (!m_LibraryKind.empty() && !m_Build.m_Checking &&
        !(m_LibraryKind == "reloadable" && m_Options.m_Build.m_Release && k_HasDylibEmit &&
          !m_Options.m_Build.m_HotReload))
    {
        command.insert(command.end(), {"--lib", m_LibraryKind}); // RF2.a2
        if (!m_Header.empty())
        {
            command.insert(command.end(), {"--emit-header", m_Header}); // RF2.b1
        }
    }
    if (m_Task.m_Kind != CompileKind::Program)
    {
        command.emplace_back(m_Task.m_Kind == CompileKind::Benchmarks ? "--bench" : "--test");
        if (!m_TestModules.empty())
        {
            std::string listed;
            for (const auto& name : m_TestModules)
            {
                listed += name + '\n';
            }
            auto listFile = PlanFile::Create(listed);
            if (!listFile)
            {
                return std::unexpected(listFile.error());
            }
            moduleList.emplace(std::move(*listFile));
            command.insert(command.end(), {"--test-modules", moduleList->Path().string()});
        }
    }
    struct TempFileGuard
    {
        Fs::path m_Path;
        ~TempFileGuard()
        {
            if (!m_Path.empty())
            {
                std::error_code rmEc;
                Fs::remove(m_Path, rmEc);
            }
        }
    };
    std::optional<Fs::path> effectiveTimingsPath;
    TempFileGuard tempTimingsGuard;
    TempFileGuard tempTimingsDetailGuard;
    if (!m_ReportPath.empty())
    {
        effectiveTimingsPath = m_ReportPath;
    }
    else if (m_Build.m_Json || !m_Options.m_Build.m_Timings.empty())
    {
        auto reserved = TryReserveTimingsPair(m_CacheRoot);
        if (!reserved)
        {
            return std::unexpected(reserved.error());
        }
        tempTimingsGuard.m_Path = reserved->first;
        tempTimingsDetailGuard.m_Path = reserved->second;
        effectiveTimingsPath = std::move(reserved->first);
    }
    if (effectiveTimingsPath)
    {
        command.insert(command.end(), {"--timings", effectiveTimingsPath->string()});
    }
    if (!m_Options.m_Build.m_ErrorLimit.empty())
    {
        command.insert(command.end(), {"--error-limit", m_Options.m_Build.m_ErrorLimit});
    }
    if (!m_Options.m_Build.m_BorrowScale.empty())
    {
        command.insert(command.end(), {"--borrow-work-scale", m_Options.m_Build.m_BorrowScale});
    }
    if (m_Options.m_Build.m_NoIncremental)
    {
        command.emplace_back("--no-incremental");
    }
    if (m_Options.m_Build.m_ExplainCache)
    {
        command.emplace_back("--explain-cache");
    }
    if (m_Options.m_Build.m_VerifyIncremental && !m_Build.m_Checking)
    {
        command.emplace_back("--verify-incremental");
    }
    if (!m_Options.m_Build.m_Jobs.empty() && !m_Build.m_Checking)
    {
        command.insert(command.end(), {"-j", m_Options.m_Build.m_Jobs});
    }
    if (!m_Options.m_PriorityFlag.empty())
    {
        command.push_back("--priority=" + m_Options.m_PriorityFlag);
    }
    return m_Build.m_Transport.Execute({.m_Arguments = std::move(command),
                                        .m_Destination = m_Task.m_Destination,
                                        .m_Checking = m_Build.m_Checking,
                                        .m_Timings = effectiveTimingsPath.has_value(),
                                        .m_NoopMissed = m_NoopMissed,
                                        .m_CheckCacheMissed = m_CheckCacheMissed,
                                        .m_NoopExplain = std::move(m_NoopExplain),
                                        .m_SuppressTtyProgress = m_Task.m_SuppressTtyProgress,
                                        .m_DaemonPoolSlot = m_Task.m_DaemonPoolSlot,
                                        .m_TimingsFile = effectiveTimingsPath},
                                       out);
}

auto BuildPlan::PublishAndRun(CompileResult& out) const -> std::expected<void, Project::Error>
{
    if (!out.m_Compiler)
    {
        return std::unexpected(Project::Error("PKG0010", "missing compiler output"));
    }
    if (out.m_Compiler->m_ExitCode)
    {
        out.m_ExitCode = out.m_Compiler->m_ExitCode;
        return {};
    }
    const bool k_HasDylibEmit = std::find(m_Options.m_Build.m_EmitKinds.begin(), m_Options.m_Build.m_EmitKinds.end(),
                                          "dylib") != m_Options.m_Build.m_EmitKinds.end();
    if (!m_Build.m_Json && m_Options.m_Build.m_EmitStdout && m_Options.m_Quiet && !out.m_Compiler->m_Out.empty())
    {
        std::cout.write(out.m_Compiler->m_Out.data(), static_cast<std::streamsize>(out.m_Compiler->m_Out.size()));
        std::cout.flush();
        out.m_Compiler->m_Out.clear();
    }
    if (!(m_Build.m_Checking && !m_Options.m_Build.m_EmitKinds.empty() && !k_HasDylibEmit))
    {
        if (const auto k_Ok = m_Publication.Publish(
                m_Task.m_Destination, m_Header,
                {m_Entry.m_Entry, m_CacheRoot, m_Opt, m_SanitizeKey, m_EffectiveLto, m_EffectiveDevSharedDeps},
                out.m_CopiedArtifacts);
            !k_Ok)
        {
            return k_Ok;
        }
    }
    if (m_Task.m_Kind != CompileKind::Program || m_Task.m_SkipRun)
    {
        out.m_ExitCode = 0;
        return {}; // L3 / G1b / test-bundle: caller drives the binary
    }
    const ProgramRun k_Run{m_Build.m_Command,
                           m_Build.m_Json,
                           m_Task.m_Destination,
                           m_Options.m_ProgramArguments,
                           m_Build.m_Root,
                           m_Build.m_FuzzDirectory,
                           &m_Build.m_Selected,
                           m_Options.m_Build.m_TargetSdk,
                           m_Options.m_Build.m_Runner};
    const auto k_Code = k_Run.Execute(out);
    if (!k_Code)
    {
        return std::unexpected(k_Code.error());
    }
    return {};
}
} // namespace

auto ProjectBuild::Compile(CompileTask task) const -> std::expected<CompileResult, Project::Error>
{
    BuildPlan plan(*this, std::move(task));
    if (const auto k_Ok = plan.Prepare(); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    CompileResult out;
    if (const auto k_Ok = plan.ProbeCache(out); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (!out.m_Compiler)
    {
        if (const auto k_Ok = plan.InvokeCompiler(out); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
    }
    if (const auto k_Ok = plan.PublishAndRun(out); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    return out;
}

auto ProjectBuild::CompilePrimary(ProjectReport& report, const Project::FeatureSets& features, Fs::path destination,
                                  CompileKind kind, std::string testFilter) const -> std::expected<int, Project::Error>
{
    auto local = Compile({.m_Graph = m_PackageGraph,
                          .m_ActiveFeatures = features,
                          .m_Destination = std::move(destination),
                          .m_Kind = kind,
                          .m_TestFilter = std::move(testFilter)});
    if (!local)
    {
        return std::unexpected(local.error());
    }
    report.m_Compiler = std::move(local->m_Compiler);
    report.m_Program = std::move(local->m_Program);
    report.m_Phases.insert(report.m_Phases.end(), std::make_move_iterator(local->m_Phases.begin()),
                           std::make_move_iterator(local->m_Phases.end()));
    if (m_Command == "build" || m_Command == "run")
    {
        report.m_CopiedArtifacts = std::move(local->m_CopiedArtifacts);
    }
    return local->m_ExitCode;
}
} // namespace Agni::Cli
