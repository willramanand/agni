#include "driver/Information.hpp"

#include <cstddef>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "cli/CliHelp.hpp"
#include "config.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileRequest.hpp"
#include "language/feature_inventory.inc"
#include "noop.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Annotations.hpp"
#include "target.hpp"

namespace Agni
{
namespace
{
auto TargetCapabilities() -> std::string
{
    std::string result = "[";
    std::vector<const TargetDescription*> ordered{&host_target()};
    for (const auto& target : target_descriptions())
    {
        if (std::string_view(target.name) != host_target().name)
        {
            ordered.push_back(&target);
        }
    }
    for (std::size_t i = 0; i < ordered.size(); ++i)
    {
        auto description = target_description_json(*ordered[i]);
        description.pop_back();
        if (i)
        {
            result += ',';
        }
        result += description + ",\"triple\":" + Agni::Support::JsonString(ordered[i]->llvm_triple) +
                  ",\"code_generation\":" +
                  Agni::Support::JsonString(native_target_available(*ordered[i]) ? "host_only" : "codegen_only") +
                  ",\"native_execution\":" +
                  Agni::Support::JsonString(native_target_available(*ordered[i]) ? "available_requires_host_C_toolchain"
                                                                                 : "unavailable") +
                  ",\"standard_library\":\"source_modules\"}";
    }
    return result + ']';
}
void PrintCapabilities(const TargetDescription& selected)
{
    std::cout << '{';
    Inventory::Write(std::cout);
    std::cout << ",\"component\":\"agni\",\"compiler\":\"agni\""
                 ",\"tool_version\":\"" CRUX_COMPILER_VERSION "\",\"compiler_version\":\"" CRUX_COMPILER_VERSION
                 "\",\"language_version\":\"" CRUX_LANGUAGE_VERSION
                 "\",\"syntax_addendum_version\":\"" CRUX_SYNTAX_ADDENDUM_VERSION
                 "\",\"llvm_version\":\"" CRUX_LLVM_VERSION "\",\"host\":"
              << Agni::Support::JsonString(host_target().name)
              << ",\"formatter\":{\"command\":\"agni "
                 "fmt\",\"engine\":\"shared_frontend\","
                 "\"syntax\":\"implemented_parser_subset\",\"semantic_checking\":"
                 "false},"
                 "\"cross_target_checking\":true,\"cross_compilation\":\"native_"
                 "builds_unsupported\","
                 "\"target_model\":"
              << target_description_json(selected) << ",\"builtin_annotations\":" << Annotations::CapabilitiesJson()
              << ",\"targets\":"
              << TargetCapabilities()
              // H1.5 slice 5c: the --sanitize= sets this compiler builds for the
              // selected target.
              << ",\"sanitizers\":"
              << sanitizers_json(selected)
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
        std::cout << "agni " CRUX_COMPILER_VERSION "\n";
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
        const auto* selected = find_target(request.m_Target);
        if (!selected)
        {
            RecordFailure(source, Diagnostic{"E0901",
                                             "unknown target profile '" + request.m_Target + "'",
                                             {0, 0},
                                             source.Locate({0, 0})});
            return true;
        }
        PrintCapabilities(*selected);
        return true;
    }
    return false;
}
} // namespace Agni
