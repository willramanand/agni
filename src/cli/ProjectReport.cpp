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
#include "diagnostic_render.hpp"
#include "package/Features.hpp"
#include "progress.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "support/ToolName.hpp"
#include "target.hpp"

namespace Agni::Cli
{
auto ElapsedMilliseconds(std::chrono::steady_clock::time_point start) -> double
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void ProjectReport::Emit(int code, const std::string& diagnostic, const std::string& message) const
{
    Agni::progress::stop(); // the report never lands on the progress line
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
        const auto k_P = Agni::ansi_palette(m_Color);
        if (!m_Quiet && m_Graph)
        {
            for (const auto& w : m_Graph->m_Warnings)
            {
                if (k_Rich)
                {
                    std::cerr << k_P.yellow_bold << "warning" << k_P.reset << " (project): " << w << '\n';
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
                std::cerr << k_P.red_bold << "error[" << diagnostic << ']' << k_P.reset << k_P.bold << ": " << message
                          << k_P.reset << '\n';
            }
            else
            {
                std::cerr << diagnostic << ": " << message << '\n';
            }
            if (k_Rich && m_SuggestUsage)
            {
                std::cerr << "  " << k_P.cyan_bold << "help:" << k_P.reset << " Run `" << Agni::k_ToolName
                          << " --help` for commands and options.\n";
            }
        }
        return;
    }
    std::cout << "{\"schema_version\":\"1.0\",\"component\":"
              << Agni::Support::JsonString(std::string(Agni::k_ToolName))
              << ",\"tool_version\":"
                 "\"" CRUX_COMPILER_VERSION "\",\"command\":"
              << Agni::Support::JsonString(m_Command)
              << ",\"status\":" << Agni::Support::JsonString(code == 0 ? "success" : "error")
              << ",\"exit_code\":" << code << ",\"offline\":" << (m_Offline ? "true" : "false")
              << ",\"target_model\":" << Agni::target_description_json(*m_Target)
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
        std::size_t passed = 0, skipped = 0;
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
        std::cout << ",\"publish\":{\"name\":" << Agni::Support::JsonString(m_PublishSummary->name)
                  << ",\"version\":" << Agni::Support::JsonString(m_PublishSummary->version)
                  << ",\"registry\":" << Agni::Support::JsonString(m_PublishSummary->registry)
                  << ",\"archive_sha256\":" << Agni::Support::JsonString(m_PublishSummary->archive_sha256)
                  << ",\"tree_blake3\":" << Agni::Support::JsonString(m_PublishSummary->tree_blake3)
                  << ",\"uncompressed_bytes\":" << m_PublishSummary->uncompressed_bytes
                  << ",\"compressed_bytes\":" << m_PublishSummary->compressed_bytes
                  << ",\"dry_run\":" << (m_PublishSummary->dry_run ? "true" : "false") << ",\"files\":[";
        for (std::size_t i = 0; i < m_PublishSummary->files.size(); ++i)
        {
            std::cout << (i ? "," : "") << Agni::Support::JsonString(m_PublishSummary->files[i]);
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
        std::cout << ",\"upgrade\":{\"current_version\":" << Agni::Support::JsonString(m_UpgradeResult->current_version)
                  << ",\"target_version\":" << Agni::Support::JsonString(m_UpgradeResult->target_version)
                  << ",\"tag_name\":" << Agni::Support::JsonString(m_UpgradeResult->tag_name)
                  << ",\"repo\":" << Agni::Support::JsonString(m_UpgradeResult->repo)
                  << ",\"asset\":" << Agni::Support::JsonString(m_UpgradeResult->asset_name)
                  << ",\"install_root\":" << Agni::Support::JsonString(m_UpgradeResult->install_root)
                  << ",\"check_only\":" << (m_UpgradeResult->check_only ? "true" : "false")
                  << ",\"update_available\":" << (m_UpgradeResult->update_available ? "true" : "false")
                  << ",\"upgraded\":" << (m_UpgradeResult->upgraded ? "true" : "false")
                  << ",\"forced\":" << (m_UpgradeResult->forced ? "true" : "false") << '}';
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
    if (!diagnostic.empty())
    {
        std::cout << "{\"code\":" << Agni::Support::JsonString(diagnostic)
                  << ",\"message\":" << Agni::Support::JsonString(message) << '}';
    }
    std::cout << "]}\n";
}

} // namespace Agni::Cli
