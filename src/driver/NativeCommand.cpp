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
#include "driver/LinkRuntime.hpp"
#include "driver/LinkStaging.hpp"
#include "driver/SharedDependencies.hpp"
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
#include "NativeTools.hpp"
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

auto NativeCommandPlan::AddCommonOptions(std::vector<std::string>& linkExtra) const -> std::expected<void, std::string>
{
    const LinkFlavor k_TargetFlavor = TargetLinkFlavor(*m_FilePlan.m_Selected);
    const bool k_IsCoffGnu = (k_TargetFlavor == LinkFlavor::CoffGnu);
    if (m_FileRequest.m_DebugLevel != LoweringOptions::Debug::None && !k_IsCoffGnu &&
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
        linkExtra.push_back((!k_IsCoffGnu && std::string_view(m_FilePlan.m_Selected->m_Os) == "windows")
                                ? "/MAP:" + *mapFile
                                : "-Map=" + *mapFile);
    }
    if (!m_FileRequest.m_Sanitize.empty())
    {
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
        const auto k_Extra = ProfileRuntimeLinkArguments(k_IsCoffGnu ? "linux" : m_FilePlan.m_Selected->m_Os);
        if (!k_Extra)
        {
            return std::unexpected(k_Extra.error());
        }
        linkExtra.insert(linkExtra.end(), k_Extra->begin(), k_Extra->end());
    }
    // CR-054: declared library search directories (`--link-dir=`), in precedence order.
    for (const auto& dir : m_FileRequest.m_LinkLibraryDirs)
    {
        linkExtra.push_back(std::string_view(m_FilePlan.m_Selected->m_Os) == "windows" ? "/LIBPATH:" + dir
                                                                                       : "-L" + dir);
    }
    // R6a.8 (D988): validated bare names -> `name.lib` / `-lname`, resolved by
    // the linker's own SDK / toolchain search paths (or declared `--link-dir=`).
    for (const auto& named : m_FileRequest.m_LinkLibraries)
    {
        linkExtra.push_back(LinkLibraryArgument(*m_FilePlan.m_Selected, named));
    }
    if (m_FileRequest.m_LinkCpp)
    {
        if (!k_IsCoffGnu && std::string_view(m_FilePlan.m_Selected->m_Os) == "windows")
        {
            linkExtra.emplace_back("libcpmt.lib");
        }
        else if (std::string_view(m_FilePlan.m_Selected->m_Os) == "macos")
        {
            linkExtra.emplace_back("-lc++");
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
    const bool k_IsCoffGnu = (TargetLinkFlavor(*m_FilePlan.m_Selected) == LinkFlavor::CoffGnu);
    if (shared.m_Result)
    {
        if (m_WindowsOs && !k_IsCoffGnu)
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
        else if (!m_WindowsOs)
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
            if (!(isCrossLink && TargetLinkFlavor(*m_FilePlan.m_Selected) == LinkFlavor::CoffGnu))
            {
                linkExtra.push_back("/DEF:" + k_Definition.string());
                linkExtra.push_back("/IMPLIB:" + m_StagedImplib.m_Path.string());
            }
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
            linkExtra.push_back("--version-script=" + k_Exports.string());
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
    const bool k_IsCoffGnu = (TargetLinkFlavor(*m_FilePlan.m_Selected) == LinkFlavor::CoffGnu);
    const char* const k_TuningOs = k_IsCoffGnu ? "linux" : m_FilePlan.m_Selected->m_Os;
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
        if (m_WindowsOs && !k_IsCoffGnu && m_FileRequest.m_DebugLevel != LoweringOptions::Debug::None)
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
    const auto k_Tuned = ReleaseLinkArguments(k_TuningOs, m_FileRequest.m_OptLevel);
    linkExtra.insert(linkExtra.end(), k_Tuned.begin(), k_Tuned.end());
    const auto k_GcArgs =
        DeadStripLinkArguments(k_TuningOs, m_FileRequest.m_DebugLevel != LoweringOptions::Debug::None);
    linkExtra.insert(linkExtra.end(), k_GcArgs.begin(), k_GcArgs.end());
    const auto k_ThreadArgs = LinkerThreadArguments(k_TuningOs, k_FinalLinkThreads);
    linkExtra.insert(linkExtra.end(), k_ThreadArgs.begin(), k_ThreadArgs.end());
    if (m_FilePlan.m_ThinLto)
    {
        const auto k_ThinltoCache = m_Cache / "thinlto-cache";
        std::error_code dirEc;
        Fs::create_directories(k_ThinltoCache, dirEc);
        if (dirEc)
        {
            return std::unexpected("cannot create ThinLTO cache directory " + k_ThinltoCache.string() + ": " +
                                   dirEc.message());
        }
        const auto k_LtoArgs =
            ThinLtoLinkArguments(k_TuningOs, k_ThinltoCache, m_FileRequest.m_OptLevel, k_FinalLinkThreads);
        linkExtra.insert(linkExtra.end(), k_LtoArgs.begin(), k_LtoArgs.end());
    }

    return k_CpuBudget;
}
auto NativeCommandPlan::PrepareCross(Source& source, const SharedDependencies& shared,
                                     const std::vector<std::string>& linkInputs, size_t linkThreads,
                                     const CrossLinkSdk& sdk, const CrossLinkTools& tools) const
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
    const LinkFlavor k_TargetFlavor = TargetLinkFlavor(*m_FilePlan.m_Selected);
    CrossLinkOptions crossOpts;
    crossOpts.m_Flavor = (k_TargetFlavor == LinkFlavor::CoffGnu) ? CrossLinkFlavor::CoffGnu : CrossLinkFlavor::ElfGnu;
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
        if (k_TargetFlavor == LinkFlavor::CoffGnu)
        {
            crossOpts.m_ImportLibOutput = m_StagedImplib.m_Path;
            const Fs::path k_DefPath = m_Staging.m_Path / "library.def";
            std::error_code defEc;
            if (Fs::is_regular_file(k_DefPath, defEc) && !defEc)
            {
                crossOpts.m_DefFile = k_DefPath;
            }
        }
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
    Fs::path resDir = NativeTools::ClangResourceDir();
    if (resDir.empty() && !tools.m_Clang.empty())
    {
        const Fs::path k_Probe = tools.m_Clang.parent_path().parent_path() / "lib" / "clang" / "23";
        std::error_code resEc;
        if (Fs::is_directory(k_Probe, resEc) && !resEc)
        {
            resDir = k_Probe;
        }
    }
    crossOpts.m_ResourceDir = std::move(resDir);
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
    const bool k_CoopEnabled = CoopAdmissionEnabled();
    const AdmissionLease k_LinkLease =
        k_CoopEnabled ? DefaultAdmissionBudget().Acquire(ResourceClass::Linker, 1, 1) : AdmissionLease{};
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
        record.m_AdmittedWorkers = k_CoopEnabled ? k_LinkLease.Workers() : 1;
        record.m_PeakActiveWorkers = 1;
        record.m_TasksTotal = 1;
        record.m_BatchesDispatched = 1;
        record.m_WorkUs = k_WallUs;
        record.m_WallUs = k_WallUs;
        record.m_CriticalTaskUs = k_WallUs;
        record.m_BytesReserved = k_LinkLease.ReservedBytes();
        record.m_LocalFallbacks = (k_CoopEnabled && k_LinkLease.Workers() == 0) ? 1 : 0;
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
        const std::string k_Message =
            !m_UnsetEnvironment.empty()
                ? "native link failed using verified target SDK (check SDK libraries, target tools, and link inputs)"
                : "native link failed; the link line (linker, libraries, C runtime "
                  "and SDK paths) was captured when the compiler was configured: "
                  "after a C SDK or toolchain update, reconfigure and rebuild the "
                  "compiler";
        RecordFailure(source, Diagnostic{"E9002", k_Message, {0, 0}, source.Locate({0, 0})});
        return false;
    }
    return true;
}
} // namespace Agni
