#include "driver/Information.hpp"

#include <cstddef>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "cli/CliHelp.hpp"
#include "cli/TargetDoctor.hpp"
#include "config.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileRequest.hpp"
#include "language/feature_inventory.inc"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "platform/Environment.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Annotations.hpp"
#include "Target.hpp"
#include "toolchain/HostLayout.hpp"

#ifndef AGNI_PORTABLE_FLAVOR
#define AGNI_PORTABLE_FLAVOR 0
#endif

namespace Agni
{
namespace
{
auto TargetCapabilities(const TargetDescription& selected, std::string_view explicitSdkPath, bool& anyCrossSdk)
    -> std::string
{
    anyCrossSdk = false;
    std::string result = "[";
    std::vector<const TargetDescription*> ordered{&HostTarget()};
    for (const auto& target : TargetDescriptions())
    {
        if (std::string_view(target.m_Name) != HostTarget().m_Name)
        {
            ordered.push_back(&target);
        }
    }
    for (std::size_t i = 0; i < ordered.size(); ++i)
    {
        auto description = TargetDescriptionJson(*ordered[i]);
        description.pop_back();
        if (i)
        {
            result += ',';
        }
        const std::string_view k_SdkForTarget =
            ordered[i]->m_Name == selected.m_Name ? explicitSdkPath : std::string_view();
        const auto k_Doctor = Cli::InspectTarget(*ordered[i], k_SdkForTarget, false);
        const bool k_CanLink = k_Doctor.m_Link.m_Executable;
        if (!Cli::IsHostTarget(*ordered[i]) && k_Doctor.m_Provider == Cli::TargetProvider::ExternalSdk && k_CanLink)
        {
            anyCrossSdk = true;
        }
        const std::string_view k_CodeGen = k_Doctor.m_Provider == Cli::TargetProvider::HostNative ? "host_only"
                                           : k_CanLink                                            ? "external_sdk"
                                                                                                  : "codegen_only";
        const std::string_view k_NativeExec = k_Doctor.m_Execution.m_Direct ? "available_requires_host_C_toolchain"
                                              : k_Doctor.m_Execution.m_Runner == "qemu-user" ? "runner_qemu_user"
                                                                                             : "unavailable";
        result += description + ",\"triple\":" + Agni::Support::JsonString(ordered[i]->m_LlvmTriple) +
                  ",\"code_generation\":" + Agni::Support::JsonString(k_CodeGen) +
                  ",\"native_execution\":" + Agni::Support::JsonString(k_NativeExec) +
                  ",\"standard_library\":\"source_modules\"" +
                  ",\"capabilities\":" + Cli::TargetCapabilityObjectJson(k_Doctor) + '}';
    }
    return result + ']';
}
auto ActiveToolchainMode() -> std::string
{
    constexpr bool k_PortableFlavor = AGNI_PORTABLE_FLAVOR != 0;
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        return k_PortableFlavor ? "bundled" : "system";
    }
    std::filesystem::path devBuildDir;
    const std::string_view k_ConfiguredDev = AGNI_DEVELOPMENT_BINARY_DIR;
    if (!k_ConfiguredDev.empty())
    {
        std::error_code ec;
        const auto k_DevCanon = std::filesystem::weakly_canonical(std::filesystem::path(k_ConfiguredDev), ec);
        if (!ec)
        {
            const auto k_ExeCanon = std::filesystem::weakly_canonical(*k_Exe, ec);
            if (!ec)
            {
                const auto k_Rel = k_ExeCanon.lexically_relative(k_DevCanon);
                if (!k_Rel.empty() && *k_Rel.begin() != "..")
                {
                    devBuildDir = k_DevCanon;
                }
            }
        }
    }
    const auto k_Layout = Toolchain::DetectHostLayout(*k_Exe, k_PortableFlavor, devBuildDir);
    if (!k_Layout)
    {
        return k_PortableFlavor ? "bundled" : "system";
    }
    return std::string(Toolchain::ToolchainModeName(k_Layout->m_Mode));
}

void PrintCapabilities(const TargetDescription& selected, std::string_view explicitSdkPath)
{
    bool anyCrossSdk = false;
    const std::string k_TargetsJson = TargetCapabilities(selected, explicitSdkPath, anyCrossSdk);
    std::cout << '{';
    Inventory::Write(std::cout);
    std::cout
        << ",\"component\":\"agni\",\"compiler\":\"agni\""
           ",\"tool_version\":\"" AGNI_COMPILER_VERSION "\",\"compiler_version\":\"" AGNI_COMPILER_VERSION
           "\",\"language_version\":\"" AGNI_LANGUAGE_VERSION
           "\",\"syntax_addendum_version\":\"" AGNI_SYNTAX_ADDENDUM_VERSION "\",\"llvm_version\":\"" AGNI_LLVM_VERSION
           "\",\"host\":"
        << Agni::Support::JsonString(HostTarget().m_Name) << ",\"default_profile\":"
        << Agni::Support::JsonString(ResolveDefaultTarget(NativeTools::BundledDefaultProfile()).m_Name)
        << ",\"portable_flavor\":" << (AGNI_PORTABLE_FLAVOR != 0 ? "true" : "false")
        << ",\"toolchain_mode\":" << Agni::Support::JsonString(ActiveToolchainMode())
        << ",\"formatter\":{\"command\":\"agni "
           "fmt\",\"engine\":\"shared_frontend\","
           "\"syntax\":\"implemented_parser_subset\",\"semantic_checking\":"
           "false},"
           "\"cross_target_checking\":true,\"cross_compilation\":"
        << Agni::Support::JsonString(anyCrossSdk ? "available" : "sdk_required")
        << ",\"target_model\":" << TargetDescriptionJson(selected)
        << ",\"builtin_annotations\":" << Annotations::CapabilitiesJson() << ",\"targets\":"
        << k_TargetsJson
        // H1.5 slice 5c: the --sanitize= sets this compiler builds for the
        // selected target.
        << ",\"sanitizers\":"
        << SanitizersJson(selected)
        // H1.7: the --debug= levels (H1.1-H1.3; DWARF on ELF, CodeView +
        // PDB on Windows).
        << ",\"debug_info\":[\"none\",\"lines\",\"full\"],"
           // H2.4a (D581): --unsafe-checks settings and which P0008 checks
           // they cover.
           "\"unsafe_checks\":{\"settings\":[\"on\",\"off\"],\"default\":{"
           "\"O0\":\"on\",\"O2\":"
           "\"off\"},\"checks\":[\"alignment\",\"zero_address\",\"address_"
           "overflow\","
           "\"overlap\",\"slice_length\"]},"
           "\"diagnostics_versions\":[\"1.1\",\"1.2\"],"
           "\"emit_kinds\":[\"mir\",\"llvm-ir\",\"asm\",\"obj\",\"dylib\"],"
           "\"coverage_formats\":[\"json\",\"lcov\",\"summary\"],"
           "\"cli_schemas\":{"
           "\"emit_json\":{\"version\":\"1.0\",\"fields\":[\"schema_version\",\"kind\",\"target\",\"opt_level\","
           "\"blocks\"]},"
           "\"test_json\":{\"version\":\"1.0\",\"fields\":[\"schema_version\",\"results\",\"summary\"]},"
           "\"coverage_json\":{\"version\":\"1.0\",\"fields\":[\"schema_version\",\"files\",\"total_line_pct\",\"total_"
           "branch_pct\"]},"
           "\"inspect_symbol\":{\"version\":\"1.0\",\"fields\":[\"schema_version\",\"kind\",\"symbol\",\"signature\","
           "\"fields\",\"variants\",\"is_copy\",\"fails\",\"visibility\",\"import_path\",\"doc\",\"span\"]},"
           "\"inspect_layout\":{\"version\":\"1.0\",\"fields\":[\"schema_version\",\"target_triple\",\"types\"]},"
           "\"inspect_ownership\":{\"version\":\"1.0\",\"fields\":[\"schema_version\",\"file\",\"events\"]},"
           "\"audit_orphans\":{\"version\":\"1.0\",\"fields\":[\"schema_version\",\"unreachable_pub\",\"field_"
           "anomalies\",\"unused_dependencies\",\"circular_imports\"]},"
           "\"context_slice\":{\"version\":\"1.0\",\"fields\":[\"schema_version\",\"target\",\"token_budget\","
           "\"estimated_tokens\",\"enclosing\",\"referenced_contracts\",\"diagnostics\",\"verification_command\"]},"
           "\"debug_probe\":{\"version\":\"1.0\",\"fields\":[\"schema_version\",\"target\",\"stop_reason\","
           "\"location\",\"locals\",\"eval\",\"registers\",\"memory\",\"stack\"]},"
           "\"flight_recorder\":{\"version\":\"1.0\",\"env\":\"AGNI_FLIGHT_RECORDER\",\"fields\":[\"schema_version\","
           "\"signal\",\"panic_message\",\"process_id\",\"thread_id\",\"threads\",\"frames\"]}"
           "},"
           "\"ownership_analysis\":\"intraprocedural_loans_resource_moves_"
           "and_cleanup\","
           "\"conservative_analysis_diagnostic\":\"E0902\",\"parser_"
           "recovery\":\"statements_and_"
           "declarations\",\"semantic_recovery\":\"declarations\",\"cache_"
           "scope\":\"whole_local_"
           "module_graph\"}\n";
}
} // namespace

auto HandleInformationRequest(const FileRequest& request, Source& source) -> bool
{
    if (request.m_Command == "help" || request.m_Command == "--help" || request.m_Command == "-h")
    {
        Agni::PrintCliHelp(request.m_Json ? "never" : request.m_ColorFlag);
        return true;
    }
    if (request.m_Command == "--version")
    {
        std::cout << "agni " AGNI_COMPILER_VERSION "\n";
        return true;
    }
    if (request.m_Command == "capabilities")
    {
        if (!request.m_Input.empty())
        {
            RecordFailure(source,
                          Diagnostic{"E0005", "capabilities takes no source input", {0, 0}, source.Locate({0, 0})});
            return true;
        }
        const auto* selected = FindTarget(request.m_Target);
        if (!selected)
        {
            RecordFailure(source, Diagnostic{"E0901",
                                             "unknown target profile '" + request.m_Target + "'",
                                             {0, 0},
                                             source.Locate({0, 0})});
            return true;
        }
        PrintCapabilities(*selected, request.m_TargetSdk);
        return true;
    }
    return false;
}
} // namespace Agni
