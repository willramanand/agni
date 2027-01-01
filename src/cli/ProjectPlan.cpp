#include "cli/ProjectPlan.hpp"

#include <chrono>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "CSource.hpp"
#include "cli/CInterop.hpp"
#include "cli/CompilerInputs.hpp"
#include "cli/ManifestBindings.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/TargetDoctor.hpp"
#include "cli/TestInputs.hpp"
#include "GitSource.hpp"
#include "integrations/veyl/ProjectBuild.hpp"
#include "LintPolicy.hpp"
#include "package/CImports.hpp"
#include "package/CInputs.hpp"
#include "package/CSourceLock.hpp"
#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/LinkInputs.hpp"
#include "package/Resolve.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "support/GeneratedSourceTree.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"

namespace Agni::Cli
{
namespace Cp = Agni::Project;
namespace Fs = std::filesystem;

auto ProjectPlan::Create(ProjectOptions& options, ProjectReport& report, const Fs::path& customCacheRoot,
                         bool checkOrLint) -> std::expected<ProjectPlan, Cp::Error>
{
    ProjectPlan plan;
    Fs::path logicalRoot;
    auto rootRes = Cp::TryDiscover(options.m_Manifest, &logicalRoot);
    if (!rootRes)
    {
        return std::unexpected(rootRes.error());
    }
    plan.m_Root = std::move(*rootRes);
    const bool k_Prepare = report.m_Command == "fetch" || report.m_Command == "build" || report.m_Command == "run" ||
                           report.m_Command == "test" || report.m_Command == "bench" || report.m_Command == "fuzz" ||
                           options.m_Vendor;
    // D-B20: a workspace root without [package] only fetches (the lock of every
    // member); refused before resolve, which would write agni.lock first.
    const auto k_VirtualWsRes = Cp::TryVirtualWorkspaceRoot(plan.m_Root);
    if (!k_VirtualWsRes)
    {
        return std::unexpected(k_VirtualWsRes.error());
    }
    const bool k_VirtualWs = *k_VirtualWsRes;
    if (report.m_Command != "fetch" && k_VirtualWs)
    {
        return std::unexpected(Cp::Error("PKG0001", report.m_Command +
                                                        " needs a package; run it in a workspace member "
                                                        "(--manifest-path MEMBER/" +
                                                        std::string("agni.toml") + ")"));
    }
    if (const auto k_Ok = plan.Resolve(options, report, k_Prepare, logicalRoot); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (!report.m_Graph)
    {
        return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
    }
    if (report.m_Command == "fetch")
    {
        const auto k_CsFetch = Cp::PrepareCSources(
            *report.m_Graph, plan.m_FeatureSets, *report.m_Target,
            plan.m_ProfileChain.empty() ? (options.m_Build.m_Release ? "release" : "dev") : plan.m_ProfileChain.front(),
            options.m_Build.m_Release ? 2 : 0, options.m_Build.m_Release ? "none" : "full",
            report.m_Offline ? Cp::GitFetch::Offline : Cp::GitFetch::Allowed, false);
        if (!k_CsFetch)
        {
            return std::unexpected(k_CsFetch.error());
        }
        if (const auto k_Ok = Cp::TryRecordCSourceLock(plan.m_Root, k_CsFetch->m_LockRows, report.m_Locked); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        return plan;
    }
    for (const auto& [k_Id, k_Package] : report.m_Graph->m_Packages)
    {
        if (k_Id != report.m_Graph->m_Entry && (!k_Package.m_BuildDir.empty() || !k_Package.m_CopyTo.empty()))
        {
            return std::unexpected(
                Cp::Error("PKG0001", "[build] is root package only; dependency " + k_Package.m_Name + " sets it"));
        }
    }
    const auto& entryBuildPkg = report.m_Graph->m_Packages.at(report.m_Graph->m_Entry);
    plan.m_EffectiveBuildRoot = Agni::Cli::ResolveBuildRoot(
        plan.m_Root, options.m_Build.m_BuildDir,
        entryBuildPkg.m_BuildDirPath.empty() ? std::nullopt : std::optional<Fs::path>(entryBuildPkg.m_BuildDirPath));
    if (!options.m_Build.m_CopyTo.empty())
    {
        std::error_code ec;
        const auto k_AbsCopy = Fs::absolute(options.m_Build.m_CopyTo, ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0002", "cannot resolve --copy-to path"));
        }
        plan.m_EffectiveCopyTo = k_AbsCopy.lexically_normal();
    }
    else
    {
        plan.m_EffectiveCopyTo = entryBuildPkg.m_CopyToPath;
    }
    if (report.m_Command == "plan")
    {
        return plan;
    }
    if (const auto k_Ok = plan.PrepareSources(options, report, customCacheRoot, k_Prepare); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (const auto k_Ok = plan.PrepareBindings(options, report, k_Prepare, checkOrLint); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (options.m_Vendor)
    {
        return plan;
    }
    if (const auto k_Ok = plan.PrepareCompilation(options, report); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (k_Prepare && !plan.m_LibraryBuild)
    {
        if (const auto k_Ok = plan.ResolveLinks(report, customCacheRoot); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
    }
    plan.m_Action = ProjectAction::Compile;
    return plan;
}

auto ProjectPlan::Resolve(ProjectOptions& options, ProjectReport& report, bool prepare, const Fs::path& logicalRoot)
    -> std::expected<void, Cp::Error>
{
    const auto k_Start = std::chrono::steady_clock::now();
    auto graphRes = Cp::TryResolve(m_Root, report.m_Locked, prepare, report.m_Offline, logicalRoot);
    if (!graphRes)
    {
        return std::unexpected(graphRes.error());
    }
    report.m_Graph = std::move(*graphRes);
    // H5.3a: the root package's profile chain (custom profiles inherit dev /
    // release, D-H5.7) and every package's feature set (slice 2: dependents'
    // requests + the CLI's root choice, closed over [features] entries); both
    // reach the compiler in plan v2.
    {
        const auto& own = report.m_Graph->m_Packages.at(report.m_Graph->m_Entry);
        if (!options.m_Build.m_Profile.empty() && options.m_Build.m_Profile != "dev" &&
            options.m_Build.m_Profile != "release")
        {
            const auto k_Found = own.m_ProfileInherits.find(options.m_Build.m_Profile);
            if (k_Found == own.m_ProfileInherits.end())
            {
                return std::unexpected(Cp::Error("PKG0001", "--profile names no profile of the root package"));
            }
            options.m_Build.m_Release = k_Found->second == "release";
            m_ProfileChain = {options.m_Build.m_Profile, k_Found->second};
        }
        auto featuresRes = Cp::TryResolveFeatures(
            *report.m_Graph,
            {options.m_Build.m_RequestedFeatures, !options.m_Build.m_NoDefaultFeatures, options.m_Build.m_AllFeatures});
        if (!featuresRes)
        {
            return std::unexpected(featuresRes.error());
        }
        m_FeatureSets = std::move(*featuresRes);
    }
    report.m_Phases.push_back({report.m_Graph->m_ReusedLock ? "locked_graph_validation" : "local_resolution",
                               Agni::Cli::ElapsedMilliseconds(k_Start), report.m_Graph->m_ReusedLock});
    return {};
}

auto ProjectPlan::PrepareSources(const ProjectOptions& options, const ProjectReport& report,
                                 const Fs::path& customCacheRoot, bool prepare) -> std::expected<void, Cp::Error>
{
    // VG G3a (PK.2): prepare active [c-source.*] entries across the package
    // graph.
    if (!report.m_Graph)
    {
        return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
    }
    const auto& csEntryPkg = report.m_Graph->m_Packages.at(report.m_Graph->m_Entry);
    const int k_CsManifestOpt = options.m_Build.m_Release ? csEntryPkg.m_OptLevelRelease : csEntryPkg.m_OptLevelDev;
    const int k_CsOpt = !options.m_Build.m_OptLevel.empty() ? (options.m_Build.m_OptLevel[0] - '0')
                        : k_CsManifestOpt >= 0              ? k_CsManifestOpt
                                                            : (options.m_Build.m_Release ? 2 : 0);
    const auto& csManifestDbg = options.m_Build.m_Release ? csEntryPkg.m_DebugRelease : csEntryPkg.m_DebugDev;
    const std::string k_CsDbg = !options.m_Build.m_Debug.empty() ? options.m_Build.m_Debug
                                : !csManifestDbg.empty()         ? csManifestDbg
                                : options.m_Build.m_Release      ? "none"
                                                                 : "full";
    const auto k_ResolveSdkSysroot = [&]() -> Fs::path
    {
        if (!report.m_TargetSdkSysroot.empty())
        {
            return report.m_TargetSdkSysroot;
        }
        if (!report.m_Target)
        {
            return {};
        }
        if (options.m_Build.m_TargetSdk.empty() && Agni::IsHostTarget(*report.m_Target))
        {
            return {};
        }
        const auto k_Doctor = InspectTarget(*report.m_Target, options.m_Build.m_TargetSdk, false, false);
        if (k_Doctor.m_Provider != TargetProvider::ExternalSdk || k_Doctor.m_Sdk.m_Sysroot.empty())
        {
            return {};
        }
        return k_Doctor.m_Sdk.m_Path / k_Doctor.m_Sdk.m_Sysroot;
    };
    const Fs::path k_SdkSysroot = k_ResolveSdkSysroot();
    auto csRes = Cp::PrepareCSources(
        *report.m_Graph, m_FeatureSets, *report.m_Target,
        m_ProfileChain.empty() ? (options.m_Build.m_Release ? "release" : "dev") : m_ProfileChain.front(), k_CsOpt,
        k_CsDbg,
        !prepare           ? Cp::GitFetch::Unprepared
        : report.m_Offline ? Cp::GitFetch::Offline
                           : Cp::GitFetch::Allowed,
        prepare, customCacheRoot.empty() ? nullptr : &customCacheRoot, k_SdkSysroot.empty() ? nullptr : &k_SdkSysroot);
    if (!csRes)
    {
        return std::unexpected(csRes.error());
    }
    m_CsBuild = std::move(*csRes);
    if (prepare || !m_CsBuild.m_LockRows.empty())
    {
        if (const auto k_Ok = Cp::TryRecordCSourceLock(m_Root, m_CsBuild.m_LockRows, report.m_Locked); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
    }
    return {};
}

auto ProjectPlan::PrepareBindings(const ProjectOptions& options, ProjectReport& report, bool prepare, bool checkOrLint)
    -> std::expected<void, Cp::Error>
{
    // G0.3 Phase 2A: prepare `[c-interop]` headers + source-scanned `import c` /
    // `@import_c` across check (unless --locked), build, run, test, bench, fuzz,
    // and vendor.
    std::vector<Fs::path> interopTestFiles;
    if (report.m_Command == "test" || (checkOrLint && (options.m_Check.m_CheckTests || options.m_Check.m_LintCheck)) ||
        (report.m_Command == "fix" && options.m_Check.m_CheckTests))
    {
        interopTestFiles = CollectTestPrograms(m_Root);
    }
    const auto k_ExePath = Agni::TryExecutablePath();
    if (!k_ExePath)
    {
        return std::unexpected(Cp::Error("PKG0002", k_ExePath.error()));
    }
    const auto k_ExeDir = k_ExePath->parent_path();
    const bool k_AllowInteropGenerate = prepare || (checkOrLint && !report.m_Locked);
    const std::vector<std::string> k_EffProfileChain =
        m_ProfileChain.empty() ? std::vector<std::string>{options.m_Build.m_Release ? "release" : "dev"}
                               : m_ProfileChain;
    if (!report.m_Graph)
    {
        return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
    }
    Fs::path bindSysroot = report.m_TargetSdkSysroot;
    if (bindSysroot.empty() && (!options.m_Build.m_TargetSdk.empty() || !Agni::IsHostTarget(*report.m_Target)))
    {
        const auto k_SdkDoctor = InspectTarget(*report.m_Target, options.m_Build.m_TargetSdk, false, false);
        if (k_SdkDoctor.m_Provider == TargetProvider::ExternalSdk && !k_SdkDoctor.m_Sdk.m_Sysroot.empty())
        {
            bindSysroot = k_SdkDoctor.m_Sdk.m_Path / k_SdkDoctor.m_Sdk.m_Sysroot;
        }
    }
    const CInteropRequest k_Interop{
        .m_Graph = *report.m_Graph,
        .m_Target = *report.m_Target,
        .m_FeatureSets = m_FeatureSets,
        .m_ProfileChain = k_EffProfileChain,
        .m_Root = m_Root,
        .m_ExeDir = k_ExeDir,
        .m_TestFiles = interopTestFiles,
        .m_AllowGenerate = k_AllowInteropGenerate,
        .m_Locked = report.m_Locked,
        .m_Vendor = options.m_Vendor,
        .m_TestCommand = report.m_Command == "test",
        .m_Sysroot = bindSysroot,
    };
    auto interopBuild = k_Interop.Prepare();
    if (!interopBuild)
    {
        return std::unexpected(interopBuild.error());
    }
    std::vector<Cp::CImport> combinedSyntheticImports = m_CsBuild.m_SyntheticCImports;
    combinedSyntheticImports.insert(combinedSyntheticImports.end(), interopBuild->m_EntryCImports.begin(),
                                    interopBuild->m_EntryCImports.end());
    // R6a.9e: build / run / test / fuzz run bind-c for each `[c-import.*]` (its
    // manifest cache makes an unchanged header a no-op that never loads
    // libclang); check / doc only read the cache.
    const ManifestBindings k_Bindings{
        .m_Package = report.m_Graph->m_Packages.at(report.m_Graph->m_Entry),
        .m_Target = *report.m_Target,
        .m_ExtraKnownNames = interopBuild->m_LockNames,
        .m_Sysroot = bindSysroot,
    };
    if (prepare)
    {
        if (const auto k_Ok = k_Bindings.Generate(report.m_Locked, options.m_Vendor, m_CsBuild.m_SyntheticCImports);
            !k_Ok)
        {
            return k_Ok;
        }
    }
    else if (report.m_Locked)
    {
        if (const auto k_Ok = k_Bindings.CheckLock(); !k_Ok)
        {
            return k_Ok;
        }
    }
    if ((prepare || report.m_Locked) && !interopBuild->m_LockRows.empty())
    {
        const auto& rootForLock = report.m_Graph->m_Packages.at(report.m_Graph->m_Entry);
        const auto k_AllLockRows = Cp::TryReadCImportLock(m_Root);
        if (!k_AllLockRows)
        {
            return std::unexpected(k_AllLockRows.error());
        }
        std::vector<Cp::CImportLock> targetRows;
        for (const auto& r : *k_AllLockRows)
        {
            if (r.m_Target == report.m_Target->m_Name && rootForLock.m_CImports.contains(r.m_Name))
            {
                targetRows.push_back(r);
            }
        }
        for (const auto& r : interopBuild->m_LockRows)
        {
            targetRows.push_back(r);
        }
        if (const auto k_Ok = Cp::TryRecordCImportLock(m_Root, rootForLock, report.m_Target->m_Name, targetRows,
                                                       report.m_Locked, interopBuild->m_LockNames);
            !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
    }
    if (options.m_Vendor)
    {
        return {};
    }
    if (const auto k_Ok =
            Cp::TryAttachCImports(*report.m_Graph, combinedSyntheticImports, interopBuild->m_PerPkgCImports);
        !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    m_InteropLibraries = std::move(interopBuild->m_LinkLibraries);
    m_InteropLibraryDirs = std::move(interopBuild->m_LinkLibraryDirs);
    m_InteropArchives = std::move(interopBuild->m_LinkArchives);
    return {};
}

auto ProjectPlan::PrepareCompilation(const ProjectOptions& options, ProjectReport& report)
    -> std::expected<void, Cp::Error>
{
    if (!report.m_Graph)
    {
        return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
    }
    if (report.m_Graph->m_ProjectInputs.contains(report.m_Graph->m_Entry))
    {
        const auto k_Began = std::chrono::steady_clock::now();
        auto prepRes = Cp::TryPrepareProjectInputs(*report.m_Graph, options.m_Build.m_Release, report.m_Target->m_Name);
        if (!prepRes)
        {
            return std::unexpected(prepRes.error());
        }
        m_Integration = std::move(*prepRes);
        report.m_Phases.push_back(
            {m_Integration->m_Phase, Agni::Cli::ElapsedMilliseconds(k_Began), m_Integration->m_Cached});
    }
    auto compilerRes = Agni::TryExecutablePath();
    if (!compilerRes)
    {
        return std::unexpected(Cp::Error("PKG0002", compilerRes.error()));
    }
    m_Compiler = std::move(*compilerRes);
    std::error_code ec;
    if (report.m_Command == "build" &&
        (Fs::exists(Fs::symlink_status(m_Root / "agni-lint.toml", ec)) ||
         (report.m_Graph->m_Root != m_Root &&
          Fs::exists(Fs::symlink_status(report.m_Graph->m_Root / "agni-lint.toml", ec)))))
    {
        Agni::LintResolver resolver({}, Agni::Project::k_GeneratedSourceTree);
        const auto k_Policy = resolver.TryResolve(m_Root / "agni.toml");
        if (!k_Policy)
        {
            return std::unexpected(Cp::Error("PKG0001", "invalid lint policy: " + k_Policy.error()));
        }
        m_StrictBuild = (*k_Policy)->BuildChecks();
    }
    // RF1.h (F-002, D-B6): a library package (entry `lib.agni`, the `agni new
    // --lib` layout) has no `main`, so `build` checks it (no executable) instead
    // of failing E0107. RF2.a2 (history.md#library-output): a `[lib]` table makes
    // `build` link that library instead.
    const auto& rootPackage = report.m_Graph->m_Packages.at(report.m_Graph->m_Entry);
    const std::string& libKind = rootPackage.m_LibKind;
    if (!libKind.empty() && (report.m_Command == "run" || report.m_Command == "fuzz"))
    {
        return std::unexpected(
            Cp::Error("PKG0001", "a [lib] package builds a library: " + std::string(Agni::k_ToolName) + " " +
                                     report.m_Command + " has nothing to run"));
    }
    m_LibraryBuild = report.m_Command == "build" && libKind.empty() && rootPackage.m_Entry.stem() == "lib";
    if (m_LibraryBuild &&
        (!options.m_Build.m_Output.empty() || !options.m_Build.m_Timings.empty() || !options.m_Build.m_CopyTo.empty()))
    {
        return std::unexpected(Cp::Error("PKG0001", "a library package builds no executable (build checks it): "
                                                    "-o / --timings / --copy-to do not apply"));
    }
    return {};
}

auto ProjectPlan::ResolveLinks(const ProjectReport& report, const Fs::path& customCacheRoot)
    -> std::expected<void, Cp::Error>
{
    // CI.2 (project-link-inputs.md): every package's `[target.<selected>]
    // libraries`, split into system names and project library files found in its
    // own confined `library-dirs`; resolved once, before any compiler process
    // starts (PKG0001 spawns none), and the files' digests recorded in / checked
    // against the lock. Commands that link only: check / fetch / a library
    // package's check never read link inputs.
    const bool k_CustomCache = !customCacheRoot.empty();
    const auto k_LinksStateDir = std::string(".agni");
    if (!k_CustomCache)
    {
        if (const auto k_Ok =
                Agni::TryRequireNoLinks(m_Root, Fs::path(k_LinksStateDir) / "compiler", "cache directory");
            !k_Ok)
        {
            return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
        }
    }
    if (!report.m_Graph)
    {
        return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
    }
    auto linksRes = Cp::TryResolveLinkInputs(*report.m_Graph, *report.m_Target,
                                             k_CustomCache ? customCacheRoot : (m_Root / k_LinksStateDir / "compiler"));
    if (!linksRes)
    {
        return std::unexpected(linksRes.error());
    }
    m_ProjectLinks = std::move(*linksRes);
    if (const auto k_Ok = Cp::TryRecordLinkLibraryLock(m_Root, *report.m_Graph, report.m_Target->m_Name,
                                                       m_ProjectLinks.m_Files, report.m_Locked);
        !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    for (const auto& linked : m_ProjectLinks.m_Files)
    {
        if (linked.m_DynamicCrt)
        {
            // D-CI2-5: lld-link takes both CRTs without an error; say so, once.
            std::cerr << "warning: [target." << report.m_Target->m_Name << "] libraries " << linked.m_Name
                      << " was built for the dynamic C runtime (/MD, msvcrt) but "
                         "programs link the static one (/MT, libcmt); the executable "
                         "would carry both. Rebuild it /MT (Rust: -C "
                         "target-feature=+crt-static)\n";
        }
    }
    return {};
}
} // namespace Agni::Cli
