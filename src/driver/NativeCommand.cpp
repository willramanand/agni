#include "driver/NativeCommand.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "backend/llvm/Emit.hpp"
#include "base/concurrency/AdmissionBudget.hpp"
#include "base/concurrency/SchedulerTrace.hpp"
#include "ffi/CHeader.hpp"
#include "Daemon.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/link/AndroidNdkResolver.hpp"
#include "driver/LinkRuntime.hpp"
#include "driver/LinkStaging.hpp"
#include "driver/SharedDependencies.hpp"
#include "link/AndroidLinkPlan.hpp"
#include "link/CrossLinkPlan.hpp"
#include "link/DevDeps.hpp"
#include "link/LinkOptions.hpp"
#include "link/LinkPlan.hpp"
#include "link/ThinLto.hpp"
#include "lowering/api/Options.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Natvis.hpp"
#include "Noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/ProcessTuning.hpp"
#include "platform/Subprocess.hpp"
#include "Progress.hpp"
#include "RuntimeEmbed.hpp"
#include "source/SourceFile.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
auto ParseAndroidApiFromTriple(std::string_view triple) -> int
{
    for (const std::string_view k_Prefix : {"aarch64-linux-android", "x86_64-linux-android"})
    {
        if (triple.starts_with(k_Prefix) && triple.size() > k_Prefix.size())
        {
            const std::string_view k_Suffix = triple.substr(k_Prefix.size());
            int api = 0;
            for (const char k_C : k_Suffix)
            {
                if (k_C < '0' || k_C > '9')
                {
                    return 0;
                }
                api = api * 10 + (k_C - '0');
                if (api > k_MaxSupportedAndroidApi)
                {
                    return 0;
                }
            }
            return api;
        }
    }
    return 0;
}

auto ResolveAndroidProductKind(const FileRequest& request) -> AndroidProductKind
{
    if (request.m_LibraryKind == "static")
    {
        return AndroidProductKind::StaticArchive;
    }
    if (request.m_LibraryKind == "shared")
    {
        return AndroidProductKind::SharedLibrary;
    }
    if (request.m_LibraryKind == "reloadable")
    {
        return AndroidProductKind::ReloadableLibrary;
    }
    if (request.m_TestBuild)
    {
        return AndroidProductKind::TestExecutable;
    }
    return AndroidProductKind::Executable;
}
} // namespace

auto NativeCommandPlan::AddCommonOptions(std::vector<std::string>& linkExtra) const -> std::expected<void, std::string>
{
    if (m_FileRequest.m_DebugLevel != LoweringOptions::Debug::None &&
        std::string_view(m_FilePlan.m_Selected->m_Os) == "windows")
    {
        // The executable records the published PDB name, not the staged one.
        auto pdbName = m_FileRequest.m_Output.filename();
        if (m_IsReloadable)
        {
            const auto k_PdbLeaf = m_FileRequest.m_Output.stem().string() + "-" + m_ReloadNonce + ".pdb";
            std::error_code absEc;
            const auto k_AbsOut = Fs::absolute(m_FileRequest.m_Output, absEc);
            pdbName = absEc ? Fs::path(k_PdbLeaf) : (k_AbsOut.parent_path() / k_PdbLeaf);
        }
        else
        {
            pdbName.replace_extension(".pdb");
        }
        // H1.3b (D500): the Agni natvis views (fixed + this program's payload
        // enums) go into the PDB; they change the PDB only, never the objects or
        // the exe code.
        const auto k_Natvis = m_Staging.m_Path / "agni.natvis";
        if (auto wr = TryWriteWholeFile(k_Natvis, NatvisFor(m_Program, EmbeddedNatvis())); !wr)
        {
            return std::unexpected(wr.error());
        }
        linkExtra = {"/DEBUG:GHASH", "/PDB:" + m_StagedPdb.m_Path.string(), "/PDBALTPATH:" + pdbName.string(),
                     "/NATVIS:" + k_Natvis.string(),
                     // H1.6b (D523): keep the remapped relative source paths (as
                     // the panic line prints them); lld would make them absolute
                     // against the link's cwd, naming a file that does not exist.
                     "/PDBSOURCEPATH:."};
    }
    // Test-only (link-size ctest, D-C39): AGNI_INTERNAL_LINK_MAP=<file> asks the
    // linker for its map (which input sections survived GC); the output bytes do
    // not change.
    if (const auto k_MapEnv = TryEnvironmentValue("AGNI_INTERNAL_LINK_MAP");
        k_MapEnv && *k_MapEnv && !(*k_MapEnv)->empty())
    {
        const auto& mapFile = *k_MapEnv;
        linkExtra.push_back(std::string_view(m_FilePlan.m_Selected->m_Os) == "windows" ? "/MAP:" + *mapFile
                                                                                       : "-Map=" + *mapFile);
    }
    if (!m_FileRequest.m_Sanitize.empty())
    {
        if (std::string_view(m_FilePlan.m_Selected->m_Os) == "android")
        {
            return std::unexpected("sanitizers ('" + m_FileRequest.m_Sanitize +
                                   "') are explicitly disabled for Android builds (reason: "
                                   "android_operation_unsupported)");
        }
        // H1.5 (D82): the runtime libs the driver's -fsanitize=<set> line would
        // add.
        const auto k_Extra = SanitizerLinkArguments(m_FileRequest.m_Sanitize);
        if (!k_Extra)
        {
            return std::unexpected(k_Extra.error());
        }
        linkExtra.insert(linkExtra.end(), k_Extra->begin(), k_Extra->end());
    }
    if ((m_FilePlan.m_PgoMode == PgoMode::Generate || m_FileRequest.m_Coverage) &&
        m_FileRequest.m_LibraryKind != "static")
    {
        if (std::string_view(m_FilePlan.m_Selected->m_Os) == "android")
        {
            return std::unexpected("PGO/coverage instrumentation is explicitly disabled for Android builds (reason: "
                                   "android_operation_unsupported)");
        }
        const auto k_Extra = ProfileRuntimeLinkArguments(m_FilePlan.m_Selected->m_Os);
        if (!k_Extra)
        {
            return std::unexpected(k_Extra.error());
        }
        linkExtra.insert(linkExtra.end(), k_Extra->begin(), k_Extra->end());
    }
    // R6a.8 (D988): validated bare names -> `name.lib` / `-lname`, resolved by
    // the linker's own SDK / toolchain search paths only.
    for (const auto& named : m_FileRequest.m_LinkLibraries)
    {
        linkExtra.push_back(LinkLibraryArgument(*m_FilePlan.m_Selected, named));
    }
    if (m_FileRequest.m_LinkCpp)
    {
        if (std::string_view(m_FilePlan.m_Selected->m_Os) == "windows")
        {
            linkExtra.emplace_back("libcpmt.lib");
        }
        else if (std::string_view(m_FilePlan.m_Selected->m_Os) == "macos")
        {
            linkExtra.emplace_back("-lc++");
        }
        else if (std::string_view(m_FilePlan.m_Selected->m_Os) == "android")
        {
            linkExtra.emplace_back("-lc++_static");
        }
        else
        {
            linkExtra.emplace_back("-lstdc++");
        }
    }
    linkExtra.insert(linkExtra.end(), m_Runtime.m_SystemLinkArgs.begin(), m_Runtime.m_SystemLinkArgs.end());
    return {};
}
void NativeCommandPlan::AddSharedDependencies(const SharedDependencies& shared,
                                              std::vector<std::string>& linkExtra) const
{
    if (shared.m_Result)
    {
        if (m_WindowsOs)
        {
            const auto k_CrtArgs = WindowsDevDepsDynamicCrtArgs();
            linkExtra.insert(linkExtra.end(), k_CrtArgs.begin(), k_CrtArgs.end());
            if (shared.m_Result->m_IncludesRuntime)
            {
                // Moving runtime objects into dev-deps-*.dll removes their embedded
                // `#pragma comment(lib, ...)` directives
                // (`runtime/{panic,crash,os_random}.c`) from the EXE link; kicked-out
                // stdlib CGUs (e.g. `std.sys.windows`) still rely on these SDK import
                // libs (zero overhead when unreferenced).
                auto asciiLower = [](std::string_view s)
                {
                    std::string out(s);
                    for (char& ch : out)
                    {
                        if (ch >= 'A' && ch <= 'Z')
                        {
                            ch = static_cast<char>(ch - 'A' + 'a');
                        }
                    }
                    return out;
                };
                for (const char* rtSdkLib : {"synchronization.lib", "advapi32.lib", "bcrypt.lib"})
                {
                    if (std::none_of(linkExtra.begin(), linkExtra.end(),
                                     [&](const std::string& a)
                                     {
                                         return asciiLower(a).find(rtSdkLib) != std::string::npos;
                                     }))
                    {
                        linkExtra.emplace_back(rtSdkLib);
                    }
                }
            }
        }
        else if (std::string_view(m_FilePlan.m_Selected->m_Os) != "android")
        {
            linkExtra.emplace_back("-rpath=$ORIGIN");
            if (m_IsReloadable)
            {
                linkExtra.emplace_back("-rpath=$ORIGIN/../../..");
            }
        }
    }
}
auto NativeCommandPlan::AddExports(Source& source, const SharedDependencies& shared,
                                   std::vector<std::string>& linkExtra, bool isCrossLink) const -> bool
{
    const auto k_Fail = [&](std::string code, std::string message) -> bool
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        return false;
    };
    // RF2.a1 (history.md#library-output): a shared library links the captured
    // -shared line
    // (+ a Windows import library, a Linux soname and an export list of exactly
    // the `export C fn`s); a static one archives the same inputs (objects,
    // runtime, helpers).
    if (!isCrossLink && m_FileRequest.m_LibraryKind == "shared" && !SharedLinkAvailable())
    {
        return k_Fail("E9002", "shared libraries are unavailable: the compiler captured "
                               "no -shared link line; reconfigure the compiler");
    }
    if (!isCrossLink && m_FileRequest.m_LibraryKind == "static" && !ArchiveAvailable())
    {
        return k_Fail("E9002", "static libraries are unavailable: no archiver (llvm-ar) "
                               "was found when the compiler was configured");
    }
    if (m_FileRequest.m_LibraryKind == "shared" || m_FileRequest.m_LibraryKind == "reloadable")
    {
        if (m_WindowsOs)
        {
            // The DLL links under its staged name; a name-only module definition
            // makes the export table and import library name the published file
            // (exports still come from dllexport, D-C380).
            const auto k_Definition = m_Staging.m_Path / "library.def";
            std::string defText = "LIBRARY \"" + m_FileRequest.m_Output.filename().string() + "\"\n";
            if (m_IsReloadable)
            {
                if (shared.m_Result && shared.m_Result->m_IncludesRuntime && !shared.m_Result->m_RuntimeDllStem.empty())
                {
                    defText += "EXPORTS\n  agni_rt_bind_host = \"" + shared.m_Result->m_RuntimeDllStem +
                               ".agni_rt_bind_host\"\n";
                }
                else
                {
                    defText += "EXPORTS\n  agni_rt_bind_host\n";
                }
            }
            if (auto wr = TryWriteWholeFile(k_Definition, defText); !wr)
            {
                return k_Fail("E9000", wr.error());
            }
            linkExtra.push_back("/DEF:" + k_Definition.string());
            linkExtra.push_back("/IMPLIB:" + m_StagedImplib.m_Path.string());
        }
        else
        {
            std::string script = "{\n  global:\n";
            for (const auto& unit : m_Program.m_Units)
            {
                for (const auto& f : unit->m_Module.m_Functions)
                {
                    if (LibraryExport(m_Program, *unit, f))
                    {
                        script += "    " + f.m_LinkName + ";\n";
                    }
                }
            }
            if (!m_LibraryHeader.m_AbiSymbol.empty())
            {
                script += "    " + m_LibraryHeader.m_AbiSymbol + ";\n";
            }
            if (m_IsReloadable && !(shared.m_Result && shared.m_Result->m_IncludesRuntime))
            {
                script += "    agni_rt_bind_host;\n";
                linkExtra.emplace_back("--undefined=agni_rt_bind_host");
            }
            if (m_FilePlan.m_HotReload || m_FileRequest.m_HotReload || m_FileRequest.HasEmitKind("dylib"))
            {
                script += "    agni_hot_reload_abi_version;\n";
                script += "    agni_hot_reload_exports;\n";
            }
            script += "  local: *;\n};\n";
            const auto k_Exports = m_Staging.m_Path / "exports.map";
            if (auto wr = TryWriteWholeFile(k_Exports, script); !wr)
            {
                return k_Fail("E9000", wr.error());
            }
            linkExtra.push_back("-soname=" + m_FileRequest.m_Output.filename().string());
            linkExtra.push_back("--version-script=" + (std::string_view(m_FilePlan.m_Selected->m_Os) == "android"
                                                           ? k_Exports.generic_string()
                                                           : k_Exports.string()));
        }
    }
    return true;
}
auto NativeCommandPlan::AddTuning(size_t linkThreads, std::vector<std::string>& linkExtra) const
    -> std::expected<size_t, std::string>
{
    if (m_FileRequest.m_LibraryKind == "static")
    {
        return size_t{0};
    }
    const size_t k_EffectiveLinkThreads = (CoopAdmissionEnabled() && linkThreads > 1)
                                              ? DefaultAdmissionBudget().LinkerThreadBudget(linkThreads)
                                              : linkThreads;
    const auto [k_CpuBudget, k_FinalLinkThreads] = [&]() -> std::pair<size_t, size_t>
    {
#ifdef _WIN32
        // lld-link records all expanded options in the PDB. A variable /threads or
        // /opt:lldltojobs changes its GUID and the executable even with /Brepro.
        // LLVM honors the linker's affinity on single-group hosts. Otherwise only
        // a constant 1 fits every -j budget, including -j 1.
        if (m_WindowsOs && m_FileRequest.m_DebugLevel != LoweringOptions::Debug::None)
        {
            if (SingleProcessorGroup())
            {
                return {k_EffectiveLinkThreads, 0};
            }
            return {0, 1};
        }
#endif
        return {0, k_EffectiveLinkThreads};
    }();
    if (std::string_view(m_FilePlan.m_Selected->m_Os) == "android")
    {
        if (m_FilePlan.m_ThinLto)
        {
            return std::unexpected("ThinLTO is explicitly disabled for Android cross-toolchain links (reason: "
                                   "android_operation_unsupported)");
        }
        linkExtra.emplace_back(m_FileRequest.m_OptLevel >= 2 ? "--icf=safe" : "--icf=none");
        if (k_FinalLinkThreads > 0)
        {
            linkExtra.push_back("--threads=" + std::to_string(k_FinalLinkThreads));
        }
        return k_CpuBudget;
    }
    const auto k_Tuned = ReleaseLinkArguments(m_FilePlan.m_Selected->m_Os, m_FileRequest.m_OptLevel);
    linkExtra.insert(linkExtra.end(), k_Tuned.begin(), k_Tuned.end());
    const auto k_GcArgs =
        DeadStripLinkArguments(m_FilePlan.m_Selected->m_Os, m_FileRequest.m_DebugLevel != LoweringOptions::Debug::None);
    linkExtra.insert(linkExtra.end(), k_GcArgs.begin(), k_GcArgs.end());
    const auto k_ThreadArgs = LinkerThreadArguments(m_FilePlan.m_Selected->m_Os, k_FinalLinkThreads);
    linkExtra.insert(linkExtra.end(), k_ThreadArgs.begin(), k_ThreadArgs.end());
    if (m_FilePlan.m_ThinLto)
    {
        if (std::string_view(m_FilePlan.m_Selected->m_Os) == "android")
        {
            return std::unexpected("ThinLTO is explicitly disabled for Android cross-toolchain links (reason: "
                                   "android_operation_unsupported)");
        }
        const auto k_ThinltoCache = m_Cache / "thinlto-cache";
        std::error_code dirEc;
        Fs::create_directories(k_ThinltoCache, dirEc);
        if (dirEc)
        {
            return std::unexpected("cannot create ThinLTO cache directory " + k_ThinltoCache.string() + ": " +
                                   dirEc.message());
        }
        const auto k_LtoArgs = ThinLtoLinkArguments(m_FilePlan.m_Selected->m_Os, k_ThinltoCache,
                                                    m_FileRequest.m_OptLevel, k_FinalLinkThreads);
        linkExtra.insert(linkExtra.end(), k_LtoArgs.begin(), k_LtoArgs.end());
    }

    return k_CpuBudget;
}
auto NativeCommandPlan::PrepareAndroidCross(Source& source, const SharedDependencies& shared,
                                            const std::vector<std::string>& linkInputs, size_t linkThreads,
                                            const AndroidLinkSdk& sdk, const AndroidLinkTools& tools, int apiLevel,
                                            std::string_view apiLevelOrigin, bool explicitApiRequired) const
    -> std::expected<NativeCommand, std::string>
{
    std::vector<std::string> linkExtra;
    if (auto common = AddCommonOptions(linkExtra); !common)
    {
        return std::unexpected(common.error());
    }
    AddSharedDependencies(shared, linkExtra);
    if (!AddExports(source, shared, linkExtra, true))
    {
        return std::unexpected(std::string{});
    }
    auto linkerCpuBudget = AddTuning(linkThreads, linkExtra);
    if (!linkerCpuBudget)
    {
        return std::unexpected(linkerCpuBudget.error());
    }

    AndroidLinkOptions androidOpts;
    androidOpts.m_Target.m_Profile = m_FilePlan.m_Selected->m_Name;
    androidOpts.m_Target.m_Os = m_FilePlan.m_Selected->m_Os;
    androidOpts.m_Target.m_Arch = m_FilePlan.m_Selected->m_Arch;
    androidOpts.m_Target.m_Abi = std::string(AndroidAbiForArch(m_FilePlan.m_Selected->m_Arch));
    androidOpts.m_Target.m_ApiLevel = apiLevel;
    androidOpts.m_Target.m_ApiLevelOrigin = std::string(apiLevelOrigin);
    androidOpts.m_Kind = ResolveAndroidProductKind(m_FileRequest);
    androidOpts.m_Tools = tools;
    androidOpts.m_Sdk = sdk;
    androidOpts.m_Objects = linkInputs;
    androidOpts.m_Output = m_StagedOutput.m_Path;
    androidOpts.m_ResponseFile = m_Staging.m_Path / "link.rsp";
    androidOpts.m_Soname = m_FileRequest.m_Output.filename().string();
    androidOpts.m_EmitHeader = m_FileRequest.m_HeaderPath;
    androidOpts.m_AbiFingerprint = m_LibraryHeader.m_AbiSymbol;
    androidOpts.m_ExtraLinkerArgs = std::move(linkExtra);
    androidOpts.m_Sanitize = m_FileRequest.m_Sanitize;
    androidOpts.m_LtoEnabled = m_FilePlan.m_ThinLto;
    androidOpts.m_PgoEnabled = m_FilePlan.m_PgoMode != PgoMode::Off;
    androidOpts.m_CoverageEnabled = m_FileRequest.m_Coverage;
    androidOpts.m_ValidateInputMachines = true;
    androidOpts.m_ExplicitApiRequired = explicitApiRequired;
    androidOpts.m_AmbientEnvNames = CollectAmbientCrossEnvNames();
    if (androidOpts.m_Kind == AndroidProductKind::StaticArchive)
    {
        androidOpts.m_ArchiveStagingDir = m_Staging.m_Path / "ar-flat";
        androidOpts.m_CheckNoMainInStatic = true;
    }

    auto planned = PlanAndroidLink(androidOpts);
    if (!planned)
    {
        return std::unexpected(planned.error().Format());
    }
    auto linkArgs = std::move(planned->m_Arguments);
    if (const auto k_LineEnv = TryEnvironmentValue("AGNI_INTERNAL_LINK_LINE"); k_LineEnv && *k_LineEnv)
    {
        const auto& lineFile = *k_LineEnv;
        std::string line;
        for (const auto& argument : linkArgs)
        {
            line += argument + "\n";
        }
        if (auto wr = TryWriteWholeFile(*lineFile, line); !wr)
        {
            return std::unexpected(wr.error());
        }
    }
    if (m_FileRequest.m_Verbose && !m_FileRequest.m_Json)
    {
        const Progress::Hold k_Quiet;
        std::cerr << '[' << k_ToolName << "] android-link:";
        for (const auto& argument : linkArgs)
        {
            std::cerr << ' ' << argument;
        }
        std::cerr << '\n';
    }
    return NativeCommand{std::move(linkArgs), *linkerCpuBudget, std::move(planned->m_Environment.m_UnsetVars)};
}

auto NativeCommandPlan::PrepareCross(Source& source, const SharedDependencies& shared,
                                     const std::vector<std::string>& linkInputs, size_t linkThreads,
                                     const CrossLinkSdk& sdk, const CrossLinkTools& tools) const
    -> std::expected<NativeCommand, std::string>
{
    if (std::string_view(m_FilePlan.m_Selected->m_Os) == "android")
    {
        AndroidLinkSdk androidSdk;
        AndroidLinkTools androidTools;
        int apiLevel = m_FilePlan.m_AndroidApi;
        std::string apiOrigin = m_FilePlan.m_AndroidApiExplicit ? "cli" : "default";
        if (m_FilePlan.m_AndroidProvider)
        {
            const auto& prov = *m_FilePlan.m_AndroidProvider;
            androidSdk.m_Sysroot = prov.m_Sysroot;
            androidSdk.m_LibraryRoots = prov.m_LibraryRoots;
            androidSdk.m_NdkRevision = prov.m_NdkRevision;
            androidTools.m_NdkRoot = prov.m_NdkRoot;
            androidTools.m_Clang = prov.m_Clang;
            androidTools.m_Lld = prov.m_Lld;
            androidTools.m_Archiver = prov.m_Archiver;
            androidTools.m_Strip = prov.m_Strip;
            androidTools.m_Readelf = prov.m_Readelf;
            androidTools.m_Nm = prov.m_Nm;
            if (prov.m_ApiLevel > 0)
            {
                apiLevel = prov.m_ApiLevel;
            }
            if (!prov.m_NdkSource.empty())
            {
                apiOrigin = prov.m_NdkSource;
            }
        }
        else
        {
            androidSdk.m_Sysroot = sdk.m_Sysroot;
            androidSdk.m_LibraryRoots = sdk.m_LibraryRoots;
            androidTools.m_Clang = tools.m_Clang;
            androidTools.m_Lld = tools.m_Lld;
            androidTools.m_Archiver = tools.m_Archiver;
            if (apiLevel == 0)
            {
                const std::string_view k_Triple = m_FilePlan.m_Triple
                                                      ? std::string_view(m_FilePlan.m_Triple)
                                                      : std::string_view(m_FilePlan.m_Selected->m_LlvmTriple);
                apiLevel = ParseAndroidApiFromTriple(k_Triple);
                if (apiLevel > 0)
                {
                    apiOrigin = "target-triple";
                }
            }
        }
        return PrepareAndroidCross(source, shared, linkInputs, linkThreads, androidSdk, androidTools, apiLevel,
                                   apiOrigin, m_FilePlan.m_AndroidApiExplicit);
    }
    std::vector<std::string> linkExtra;
    if (auto common = AddCommonOptions(linkExtra); !common)
    {
        return std::unexpected(common.error());
    }
    AddSharedDependencies(shared, linkExtra);
    if (!AddExports(source, shared, linkExtra, true))
    {
        return std::unexpected(std::string{});
    }
    auto linkerCpuBudget = AddTuning(linkThreads, linkExtra);
    if (!linkerCpuBudget)
    {
        return std::unexpected(linkerCpuBudget.error());
    }
    CrossLinkOptions crossOpts;
    crossOpts.m_Target.m_Profile = m_FilePlan.m_Selected->m_Name;
    crossOpts.m_Target.m_Triple = m_FilePlan.m_Triple ? m_FilePlan.m_Triple : m_FilePlan.m_Selected->m_LlvmTriple;
    crossOpts.m_Target.m_Os = m_FilePlan.m_Selected->m_Os;
    crossOpts.m_Target.m_Arch = m_FilePlan.m_Selected->m_Arch;
    if (m_FileRequest.m_LibraryKind == "static")
    {
        crossOpts.m_Kind = CrossProductKind::StaticArchive;
        crossOpts.m_ArchiveStagingDir = m_Staging.m_Path / "ar-flat";
    }
    else if (m_FileRequest.m_LibraryKind == "shared" || m_FileRequest.m_LibraryKind == "reloadable")
    {
        crossOpts.m_Kind = CrossProductKind::SharedLibrary;
        crossOpts.m_Soname = m_FileRequest.m_Output.filename().string();
    }
    else if (m_FileRequest.m_TestBuild)
    {
        crossOpts.m_Kind = CrossProductKind::TestExecutable;
    }
    else
    {
        crossOpts.m_Kind = CrossProductKind::Executable;
    }
    crossOpts.m_Tools = tools;
    crossOpts.m_Sdk = sdk;
    crossOpts.m_Objects = linkInputs;
    crossOpts.m_Output = m_StagedOutput.m_Path;
    crossOpts.m_ResponseFile = m_Staging.m_Path / "link.rsp";
    crossOpts.m_ExtraLinkerArgs = std::move(linkExtra);
    crossOpts.m_ValidateInputMachines = true;
    crossOpts.m_AmbientEnvNames = CollectAmbientCrossEnvNames();

    auto planned = PlanCrossLink(crossOpts);
    if (!planned)
    {
        return std::unexpected(planned.error());
    }
    auto linkArgs = std::move(planned->m_Arguments);
    if (const auto k_LineEnv = TryEnvironmentValue("AGNI_INTERNAL_LINK_LINE"); k_LineEnv && *k_LineEnv)
    {
        const auto& lineFile = *k_LineEnv;
        std::string line;
        for (const auto& argument : linkArgs)
        {
            line += argument + "\n";
        }
        if (auto wr = TryWriteWholeFile(*lineFile, line); !wr)
        {
            return std::unexpected(wr.error());
        }
    }
    if (m_FileRequest.m_Verbose && !m_FileRequest.m_Json)
    {
        const Progress::Hold k_Quiet;
        std::cerr << '[' << k_ToolName << "] cross-link:";
        for (const auto& argument : linkArgs)
        {
            std::cerr << ' ' << argument;
        }
        std::cerr << '\n';
    }
    return NativeCommand{std::move(linkArgs), *linkerCpuBudget, std::move(planned->m_Environment.m_UnsetVars)};
}

auto NativeCommandPlan::Prepare(Source& source, const SharedDependencies& shared,
                                const std::vector<std::string>& linkInputs, size_t linkThreads) const
    -> std::expected<NativeCommand, std::string>
{
    if (m_FilePlan.m_AndroidProvider)
    {
        const CrossLinkSdk k_EmptySdk{};
        const CrossLinkTools k_EmptyTools{};
        return PrepareCross(source, shared, linkInputs, linkThreads, m_CrossSdk ? *m_CrossSdk : k_EmptySdk,
                            m_CrossTools ? *m_CrossTools : k_EmptyTools);
    }
    if (m_CrossSdk != nullptr && m_CrossTools != nullptr)
    {
        return PrepareCross(source, shared, linkInputs, linkThreads, *m_CrossSdk, *m_CrossTools);
    }
    std::vector<std::string> linkExtra;
    if (auto common = AddCommonOptions(linkExtra); !common)
    {
        return std::unexpected(common.error());
    }
    AddSharedDependencies(shared, linkExtra);
    if (!AddExports(source, shared, linkExtra))
    {
        return std::unexpected(std::string{});
    }
    auto linkerCpuBudget = AddTuning(linkThreads, linkExtra);
    if (!linkerCpuBudget)
    {
        return std::unexpected(linkerCpuBudget.error());
    }
    // Over ~300 objects the line can pass Windows' 32767-character limit:
    // LinkCommand
    // then moves it to a response file in staging (link-checked, under the output
    // lock). H1.1: a debug build on Windows links its CodeView into
    // `<output>.pdb` (ELF keeps DWARF in the executable). H1.3 makes the PDB a
    // recorded product (D76).
    const std::string_view k_TargetTriple = m_FilePlan.m_Triple ? std::string_view(m_FilePlan.m_Triple)
                                                                : std::string_view(m_FilePlan.m_Selected->m_LlvmTriple);
    auto linkCmd =
        m_FileRequest.m_LibraryKind == "static"
            ? ArchiveCommand(linkInputs, m_StagedOutput.m_Path, m_Staging.m_Path / "link.rsp", k_TargetTriple)
        : (m_FileRequest.m_LibraryKind == "shared" || m_FileRequest.m_LibraryKind == "reloadable")
            ? SharedLinkCommand(linkInputs, m_StagedOutput.m_Path, m_Staging.m_Path / "link.rsp", linkExtra,
                                k_TargetTriple)
            : LinkCommand(linkInputs, m_StagedOutput.m_Path, m_Staging.m_Path / "link.rsp", linkExtra, k_TargetTriple);
    if (!linkCmd)
    {
        return std::unexpected(linkCmd.error());
    }
    auto linkArgs = std::move(*linkCmd);
    // Test-only (vendor-cruxc-link ctest): AGNI_INTERNAL_LINK_LINE=<file> records
    // the link arguments, one per line.
    if (const auto k_LineEnv = TryEnvironmentValue("AGNI_INTERNAL_LINK_LINE"); k_LineEnv && *k_LineEnv)
    {
        const auto& lineFile = *k_LineEnv;
        std::string line;
        for (const auto& argument : linkArgs)
        {
            line += argument + "\n";
        }
        if (auto wr = TryWriteWholeFile(*lineFile, line); !wr)
        {
            return std::unexpected(wr.error());
        }
    }
    if (m_FileRequest.m_Verbose && !m_FileRequest.m_Json)
    {
        const Progress::Hold k_Quiet;
        std::cerr << '[' << k_ToolName << "] link:";
        for (const auto& argument : linkArgs)
        {
            std::cerr << ' ' << argument;
        }
        std::cerr << '\n';
    }

    return NativeCommand{std::move(linkArgs), *linkerCpuBudget};
}
auto NativeCommand::Execute(Source& source, Timings& timings) const -> bool
{
    const AdmissionLease k_LinkLease =
        CoopAdmissionEnabled() ? DefaultAdmissionBudget().Acquire(ResourceClass::Linker, 1, 1) : AdmissionLease{};
    const bool k_TraceEnabled = SchedulerTraceEnabled();
    const auto k_Start = k_TraceEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    int status = 0;
    bool launchFailed = false;
    {
        // The linker writes to this stderr: no progress line over its messages.
        std::optional<Progress::Hold> quiet;
        if (Progress::DrawsOnStderr())
        {
            quiet.emplace();
        }
        status = timings.Measure(
            "link",
            [&]
            {
                const bool k_HasActiveUnset = std::any_of(m_UnsetEnvironment.begin(), m_UnsetEnvironment.end(),
                                                          [](const std::string& name)
                                                          {
                                                              const auto k_Val = TryEnvironmentValue(name.c_str());
                                                              return k_Val && k_Val->has_value();
                                                          });
                if (k_HasActiveUnset)
                {
                    auto cap = TryCaptureProcess(m_Arguments, SIZE_MAX, false, 0, nullptr, &m_UnsetEnvironment, nullptr,
                                                 nullptr, true, false);
                    if (!cap)
                    {
                        RecordFailure(source, Diagnostic{"E9000", cap.error(), {0, 0}, source.Locate({0, 0})});
                        launchFailed = true;
                        return 1;
                    }
                    const auto& res = *cap;
                    if (!res.m_Out.empty())
                    {
                        std::cout << res.m_Out;
                    }
                    if (!res.m_Err.empty())
                    {
                        std::cerr << res.m_Err;
                    }
                    return res.m_ExitCode;
                }
                if (DaemonIsServerProcess() || m_CpuBudget != 0)
                {
                    auto cap = TryCaptureLinker(m_Arguments, m_CpuBudget);
                    if (!cap)
                    {
                        RecordFailure(source, Diagnostic{"E9000", cap.error(), {0, 0}, source.Locate({0, 0})});
                        launchFailed = true;
                        return 1;
                    }
                    const auto& res = *cap;
                    if (!res.m_Out.empty())
                    {
                        std::cout << res.m_Out;
                    }
                    if (!res.m_Err.empty())
                    {
                        std::cerr << res.m_Err;
                    }
                    return res.m_ExitCode;
                }
                const auto k_RunRes = TryRunProcess(m_Arguments, 0, true);
                if (!k_RunRes)
                {
                    RecordFailure(source, Diagnostic{"E9000", k_RunRes.error(), {0, 0}, source.Locate({0, 0})});
                    launchFailed = true;
                    return 1;
                }
                return *k_RunRes;
            });
    }
    if (k_TraceEnabled)
    {
        const auto k_ElapsedUs =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - k_Start).count();
        const auto k_WallUs = k_ElapsedUs > 0 ? static_cast<std::uint64_t>(k_ElapsedUs) : std::uint64_t{0};
        StageScheduleRecord record{};
        record.m_Stage = "link";
        record.m_ResourceClass = ResourceClass::Linker;
        record.m_RequestedWorkers = 1;
        record.m_AdmittedWorkers = k_LinkLease.Workers() ? k_LinkLease.Workers() : 1;
        record.m_PeakActiveWorkers = 1;
        record.m_TasksTotal = 1;
        record.m_BatchesDispatched = 1;
        record.m_WorkUs = k_WallUs;
        record.m_WallUs = k_WallUs;
        record.m_CriticalTaskUs = k_WallUs;
        record.m_BytesReserved = k_LinkLease.ReservedBytes();
        record.m_Failures = (launchFailed || status != 0) ? 1 : 0;
        RecordStageSchedule(record);
    }
    if (launchFailed)
    {
        return false;
    }
    Progress::Advance();
    if (status)
    {
        RecordFailure(source, Diagnostic{"E9002",
                                         "native link failed; the link line (linker, libraries, C runtime "
                                         "and SDK paths) was captured when the compiler was configured: "
                                         "after a C SDK or toolchain update, reconfigure and rebuild the "
                                         "compiler",
                                         {0, 0},
                                         source.Locate({0, 0})});
        return false;
    }
    return true;
}
} // namespace Agni
