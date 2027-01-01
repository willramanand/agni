#include "cli/ProjectReport.hpp"

#include <chrono>
#include <cstddef>
#include <iostream>
#include <optional>
#include <ratio>
#include <sstream>
#include <string>

#include "cli/Relay.hpp"
#include "config.hpp"
#include "DiagnosticRender.hpp"
#include "package/Features.hpp"
#include "Progress.hpp"
#include "protocol/Json.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"

namespace Agni::Cli
{
auto ElapsedMilliseconds(std::chrono::steady_clock::time_point start) -> double
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void ProjectReport::Emit(int code, const std::string& diagnostic, const std::string& message) const
{
    Agni::Progress::Stop(); // the report never lands on the progress line
    if (!m_Json)
    {
        if (code == 0 && m_Migration.m_Active && !m_Migration.m_UnifiedDiff.empty())
        {
            Relay(std::cout, m_Migration.m_UnifiedDiff);
        }
        if (m_Compiler)
        {
            // Preserve program stdout even for a nonzero child exit.
            if (!m_Program && (!m_Quiet || code != 0))
            {
                Relay(std::cout, m_Compiler->m_Out);
            }
            Relay(std::cerr, m_Compiler->m_Err);
        }
        const bool k_Rich = m_Style == Agni::DiagnosticStyle::Rich;
        const auto k_P = Agni::MakeAnsiPalette(m_Color);
        if (!m_Quiet && m_Graph)
        {
            for (const auto& w : m_Graph->m_Warnings)
            {
                if (k_Rich)
                {
                    std::cerr << k_P.m_YellowBold << "warning" << k_P.m_Reset << " (project): " << w << '\n';
                }
                else
                {
                    std::cerr << "warning: " << w << '\n';
                }
            }
        }
        if (m_Program)
        {
            Relay(std::cout, m_Program->m_Out);
            Relay(std::cerr, m_Program->m_Err);
        }
        if (!diagnostic.empty())
        {
            if (k_Rich || m_Color)
            {
                std::cerr << k_P.m_RedBold << "error[" << diagnostic << ']' << k_P.m_Reset << k_P.m_Bold << ": "
                          << message << k_P.m_Reset << '\n';
            }
            else
            {
                std::cerr << diagnostic << ": " << message << '\n';
            }
            if (k_Rich && m_SuggestUsage)
            {
                std::cerr << "  " << k_P.m_CyanBold << "help:" << k_P.m_Reset << " Run `" << Agni::k_ToolName
                          << " --help` for commands and options.\n";
            }
        }
        return;
    }
    std::cout << "{\"schema_version\":\"1.0\",\"component\":" << Agni::Support::JsonString(Agni::k_ToolName)
              << ",\"tool_version\":"
                 "\"" AGNI_COMPILER_VERSION "\",\"command\":"
              << Agni::Support::JsonString(m_Command)
              << ",\"status\":" << Agni::Support::JsonString(code == 0 ? "success" : "error")
              << ",\"exit_code\":" << code << ",\"offline\":" << (m_Offline ? "true" : "false")
              << ",\"target_model\":" << Agni::TargetDescriptionJson(*m_Target)
              << ",\"locked\":" << (m_Locked ? "true" : "false") << ",\"phases\":[";
    bool first = true;
    for (const auto& phase : m_Phases)
    {
        if (!first)
        {
            std::cout << ',';
        }
        first = false;
        std::cout << "{\"name\":" << Agni::Support::JsonString(phase.m_Name)
                  << ",\"milliseconds\":" << phase.m_Milliseconds
                  << ",\"cache_hit\":" << (phase.m_CacheHit ? (*phase.m_CacheHit ? "true" : "false") : "null") << '}';
    }
    std::cout << "],\"packages\":" << (m_Graph ? Project::RenderGraphJson(*m_Graph) : "[]");
    if (m_Compiler)
    {
        std::cout << ",\"compiler_report_json\":" << Agni::Support::JsonString(m_Compiler->m_Out)
                  << ",\"compiler_stderr\":" << Agni::Support::JsonString(m_Compiler->m_Err)
                  << ",\"compiler_output_truncated\":" << (m_Compiler->m_Truncated ? "true" : "false");
    }
    if (m_Program)
    {
        std::cout << ",\"program_stdout\":" << Agni::Support::JsonString(m_Program->m_Out)
                  << ",\"program_stderr\":" << Agni::Support::JsonString(m_Program->m_Err)
                  << ",\"program_output_truncated\":" << (m_Program->m_Truncated ? "true" : "false");
    }
    std::cout << ",\"tests\":[";
    first = true;
    for (const auto& test : m_Tests)
    {
        if (!first)
        {
            std::cout << ',';
        }
        first = false;
        std::cout << "{\"path\":" << Agni::Support::JsonString(test.m_Path) << ",\"exit_code\":" << test.m_ExitCode
                  << ",\"compiler_report_json\":" << Agni::Support::JsonString(test.m_CompilerJson)
                  << ",\"stdout\":" << Agni::Support::JsonString(test.m_Out)
                  << ",\"stderr\":" << Agni::Support::JsonString(test.m_Err)
                  << ",\"output_truncated\":" << (test.m_OutputTruncated ? "true" : "false") << '}';
    }
    std::cout << ']';
    if (m_UnitRan)
    {
        // L3 (D639): `test_cases` (one per selected declaration) + `test_summary`.
        std::size_t passed = 0;
        std::size_t skipped = 0;
        std::cout << ",\"test_cases\":[";
        first = true;
        for (const auto& test : m_UnitTests)
        {
            passed += test.m_Status == "pass" ? 1 : 0;
            skipped += test.m_Status == "skipped" ? 1 : 0; // L-3 (D1049)
            std::cout << (first ? "" : ",") << "{\"module\":" << Agni::Support::JsonString(test.m_Module)
                      << ",\"name\":" << Agni::Support::JsonString(test.m_Name) << ",\"expected_panic\":"
                      << (test.m_ExpectedPanic.empty() ? "null" : Agni::Support::JsonString(test.m_ExpectedPanic))
                      << ",\"serial\":" << (test.m_Serial ? "true" : "false") << ",\"tags\":[";
            for (std::size_t ti = 0; ti < test.m_Tags.size(); ++ti)
            {
                std::cout << (ti ? "," : "") << Agni::Support::JsonString(test.m_Tags[ti]);
            }
            std::cout << "],\"status\":" << Agni::Support::JsonString(test.m_Status)
                      << ",\"message\":" << Agni::Support::JsonString(test.m_Message)
                      << ",\"stdout\":" << Agni::Support::JsonString(test.m_Out)
                      << ",\"stderr\":" << Agni::Support::JsonString(test.m_Err) << '}';
            first = false;
        }
        std::cout << "],\"test_summary\":{\"passed\":" << passed
                  << ",\"failed\":" << m_UnitTests.size() - passed - skipped << ",\"skipped\":" << skipped
                  << ",\"filtered\":" << m_UnitFiltered << '}';
    }
    if (m_BenchRan)
    {
        const auto k_OptNum = [](const std::optional<double>& v) -> std::string
        {
            if (!v)
            {
                return "null";
            }
            std::ostringstream oss;
            oss << *v;
            return oss.str();
        };
        std::cout << ",\"bench_cases\":[";
        first = true;
        for (const auto& b : m_BenchCases)
        {
            std::cout << (first ? "" : ",") << "{\"module\":" << Agni::Support::JsonString(b.m_Module)
                      << ",\"name\":" << Agni::Support::JsonString(b.m_Name) << ",\"samples\":" << b.m_Samples
                      << ",\"iters_per_sample\":" << b.m_ItersPerSample << ",\"median_ns\":" << b.m_MedianNs
                      << ",\"p95_ns\":" << b.m_P95Ns << ",\"min_ns\":" << b.m_MinNs << ",\"mad_ns\":" << b.m_MadNs
                      << ",\"mb_per_sec\":" << k_OptNum(b.m_MbPerSec) << ",\"cpu_wall_ratio\":" << b.m_CpuWallRatio
                      << ",\"ratio_median\":" << k_OptNum(b.m_RatioMedian)
                      << ",\"ratio_min\":" << k_OptNum(b.m_RatioMin) << ",\"ratio_max\":" << k_OptNum(b.m_RatioMax)
                      << '}';
            first = false;
        }
        std::cout << ']';
    }
    if (!m_CopiedArtifacts.empty())
    {
        std::cout << ",\"copied_artifacts\":[";
        for (std::size_t i = 0; i < m_CopiedArtifacts.size(); ++i)
        {
            std::cout << (i ? "," : "") << Agni::Support::JsonString(m_CopiedArtifacts[i]);
        }
        std::cout << ']';
    }
    if (m_Graph && !m_Graph->m_Warnings.empty())
    {
        std::cout << ",\"warnings\":[";
        for (std::size_t i = 0; i < m_Graph->m_Warnings.size(); ++i)
        {
            std::cout << (i ? "," : "") << Agni::Support::JsonString(m_Graph->m_Warnings[i]);
        }
        std::cout << ']';
    }
    if (m_PublishSummary)
    {
        std::cout << ",\"publish\":{\"name\":" << Agni::Support::JsonString(m_PublishSummary->m_Name)
                  << ",\"version\":" << Agni::Support::JsonString(m_PublishSummary->m_Version)
                  << ",\"registry\":" << Agni::Support::JsonString(m_PublishSummary->m_Registry)
                  << ",\"archive_sha256\":" << Agni::Support::JsonString(m_PublishSummary->m_ArchiveSha256)
                  << ",\"tree_blake3\":" << Agni::Support::JsonString(m_PublishSummary->m_TreeBlake3)
                  << ",\"uncompressed_bytes\":" << m_PublishSummary->m_UncompressedBytes
                  << ",\"compressed_bytes\":" << m_PublishSummary->m_CompressedBytes
                  << ",\"dry_run\":" << (m_PublishSummary->m_DryRun ? "true" : "false") << ",\"files\":[";
        for (std::size_t i = 0; i < m_PublishSummary->m_Files.size(); ++i)
        {
            std::cout << (i ? "," : "") << Agni::Support::JsonString(m_PublishSummary->m_Files[i]);
        }
        std::cout << "]}";
    }
    if (m_OwnersListed)
    {
        std::cout << ",\"owners\":[";
        for (std::size_t i = 0; i < m_OwnersList.size(); ++i)
        {
            std::cout << (i ? "," : "") << "{\"github_login\":" << Agni::Support::JsonString(m_OwnersList[i].first)
                      << ",\"added_at\":" << Agni::Support::JsonString(m_OwnersList[i].second) << '}';
        }
        std::cout << ']';
    }
    if (m_UpgradeResult)
    {
        std::cout << ",\"upgrade\":{\"current_version\":"
                  << Agni::Support::JsonString(m_UpgradeResult->m_CurrentVersion)
                  << ",\"target_version\":" << Agni::Support::JsonString(m_UpgradeResult->m_TargetVersion)
                  << ",\"tag_name\":" << Agni::Support::JsonString(m_UpgradeResult->m_TagName)
                  << ",\"repo\":" << Agni::Support::JsonString(m_UpgradeResult->m_Repo)
                  << ",\"asset\":" << Agni::Support::JsonString(m_UpgradeResult->m_AssetName)
                  << ",\"install_root\":" << Agni::Support::JsonString(m_UpgradeResult->m_InstallRoot)
                  << ",\"check_only\":" << (m_UpgradeResult->m_CheckOnly ? "true" : "false")
                  << ",\"update_available\":" << (m_UpgradeResult->m_UpdateAvailable ? "true" : "false")
                  << ",\"upgraded\":" << (m_UpgradeResult->m_Upgraded ? "true" : "false")
                  << ",\"forced\":" << (m_UpgradeResult->m_Forced ? "true" : "false")
                  << ",\"is_portable\":" << (m_UpgradeResult->m_IsPortable ? "true" : "false")
                  << ",\"staged_executable\":" << Agni::Support::JsonString(m_UpgradeResult->m_StagedExecutable)
                  << ",\"activation_instructions\":"
                  << Agni::Support::JsonString(m_UpgradeResult->m_ActivationInstructions) << '}';
    }
    if (m_Migration.m_Active)
    {
        std::cout << ",\"migrate_id\":" << Agni::Support::JsonString(m_Migration.m_MigrateTarget)
                  << ",\"dry_run\":" << (m_Migration.m_DryRun ? "true" : "false")
                  << ",\"applied_files\":" << m_Migration.m_FilesChanged
                  << ",\"applied_fixes\":" << m_Migration.m_EditsApplied
                  << ",\"verified_empty_second_diff\":" << (m_Migration.m_VerifiedEmptySecondDiff ? "true" : "false")
                  << ",\"diff\":" << Agni::Support::JsonString(m_Migration.m_UnifiedDiff) << ",\"deferred\":[";
        for (std::size_t i = 0; i < m_Migration.m_Deferred.size(); ++i)
        {
            const auto& item = m_Migration.m_Deferred[i];
            std::cout << (i ? "," : "") << "{\"file\":" << Agni::Support::JsonString(item.m_File)
                      << ",\"line\":" << item.m_Line << ",\"column\":" << item.m_Column
                      << ",\"code\":" << Agni::Support::JsonString(item.m_Code)
                      << ",\"rule\":" << Agni::Support::JsonString(item.m_Rule)
                      << ",\"migration_id\":" << Agni::Support::JsonString(item.m_MigrationId)
                      << ",\"guide\":" << Agni::Support::JsonString(item.m_Guide)
                      << ",\"message\":" << Agni::Support::JsonString(item.m_Message) << '}';
        }
        std::cout << ']';
    }
    std::cout << ",\"diagnostics\":[";
    bool diagFirst = true;
    if (m_Compiler && !m_Compiler->m_Out.empty())
    {
        const auto k_Parsed = Agni::Protocol::TryParseJson(m_Compiler->m_Out);
        if (k_Parsed.m_Value && k_Parsed.m_Value->IsObject())
        {
            if (const auto* diags = k_Parsed.m_Value->Get("diagnostics"); diags && diags->IsArray())
            {
                bool hasEdits = false;
                for (const auto& item : diags->Items())
                {
                    if (item.IsObject() && item.Get("edits") != nullptr)
                    {
                        hasEdits = true;
                        break;
                    }
                }
                if (m_IncludeFixes || hasEdits)
                {
                    for (const auto& item : diags->Items())
                    {
                        std::cout << (diagFirst ? "" : ",") << item.Dump();
                        diagFirst = false;
                    }
                }
            }
        }
    }
    if (!diagnostic.empty())
    {
        std::cout << (diagFirst ? "" : ",") << "{\"code\":" << Agni::Support::JsonString(diagnostic)
                  << ",\"message\":" << Agni::Support::JsonString(message) << '}';
    }
    std::cout << "]}\n";
}

} // namespace Agni::Cli
