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

namespace Agni::cli {
double ElapsedMilliseconds(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now() - start)
      .count();
}

void ProjectReport::Emit(int code, const std::string& diagnostic,
                         const std::string& message) const {
  Agni::progress::stop();  // the report never lands on the progress line
  if (!json) {
    if (code == 0 && migration.active && !migration.unified_diff.empty()) {
      Relay(std::cout, migration.unified_diff);
    }
    if (compiler) {
      // Preserve program stdout even for a nonzero child exit.
      if (!program && (!quiet || code != 0)) {
        Relay(std::cout, compiler->m_Out);
      }
      Relay(std::cerr, compiler->m_Err);
    }
    const bool rich = style == Agni::DiagnosticStyle::Rich;
    const auto p = Agni::ansi_palette(color);
    if (!quiet && graph) {
      for (const auto& w : graph->m_Warnings) {
        if (rich) {
          std::cerr << p.yellow_bold << "warning" << p.reset
                    << " (project): " << w << '\n';
        } else {
          std::cerr << "warning: " << w << '\n';
        }
      }
    }
    if (program) {
      Relay(std::cout, program->m_Out);
      Relay(std::cerr, program->m_Err);
    }
    if (!diagnostic.empty()) {
      if (rich || color) {
        std::cerr << p.red_bold << "error[" << diagnostic << ']' << p.reset
                  << p.bold << ": " << message << p.reset << '\n';
      } else {
        std::cerr << diagnostic << ": " << message << '\n';
      }
      if (rich && suggest_usage) {
        std::cerr << "  " << p.cyan_bold << "help:" << p.reset << " Run `"
                  << Agni::k_ToolName << " --help` for commands and options.\n";
      }
    }
    return;
  }
  std::cout << "{\"schema_version\":\"1.0\",\"component\":"
            << Agni::Support::JsonString(std::string(Agni::k_ToolName))
            << ",\"tool_version\":"
               "\"" CRUX_COMPILER_VERSION "\",\"command\":"
            << Agni::Support::JsonString(command) << ",\"status\":"
            << Agni::Support::JsonString(code == 0 ? "success" : "error")
            << ",\"exit_code\":" << code
            << ",\"offline\":" << (offline ? "true" : "false")
            << ",\"target_model\":" << Agni::target_description_json(*target)
            << ",\"locked\":" << (locked ? "true" : "false") << ",\"phases\":[";
  bool first = true;
  for (const auto& phase : phases) {
    if (!first) {
      std::cout << ',';
    }
    first = false;
    std::cout << "{\"name\":" << Agni::Support::JsonString(phase.name)
              << ",\"milliseconds\":" << phase.milliseconds << ",\"cache_hit\":"
              << (phase.cache_hit ? (*phase.cache_hit ? "true" : "false")
                                  : "null")
              << '}';
  }
  std::cout << "],\"packages\":"
            << (graph ? Project::RenderGraphJson(*graph) : "[]");
  if (compiler) {
    std::cout << ",\"compiler_report_json\":" << Agni::Support::JsonString(compiler->m_Out)
              << ",\"compiler_stderr\":" << Agni::Support::JsonString(compiler->m_Err)
              << ",\"compiler_output_truncated\":"
              << (compiler->m_Truncated ? "true" : "false");
  }
  if (program) {
    std::cout << ",\"program_stdout\":" << Agni::Support::JsonString(program->m_Out)
              << ",\"program_stderr\":" << Agni::Support::JsonString(program->m_Err)
              << ",\"program_output_truncated\":"
              << (program->m_Truncated ? "true" : "false");
  }
  std::cout << ",\"tests\":[";
  first = true;
  for (const auto& test : tests) {
    if (!first) {
      std::cout << ',';
    }
    first = false;
    std::cout << "{\"path\":" << Agni::Support::JsonString(test.path)
              << ",\"exit_code\":" << test.exit_code
              << ",\"compiler_report_json\":"
              << Agni::Support::JsonString(test.compiler_json)
              << ",\"stdout\":" << Agni::Support::JsonString(test.out)
              << ",\"stderr\":" << Agni::Support::JsonString(test.err)
              << ",\"output_truncated\":"
              << (test.output_truncated ? "true" : "false") << '}';
  }
  std::cout << ']';
  if (unit_ran) {
    // L3 (D639): `test_cases` (one per selected declaration) + `test_summary`.
    std::size_t passed = 0, skipped = 0;
    std::cout << ",\"test_cases\":[";
    first = true;
    for (const auto& test : unit_tests) {
      passed += test.status == "pass" ? 1 : 0;
      skipped += test.status == "skipped" ? 1 : 0;  // L-3 (D1049)
      std::cout << (first ? "" : ",")
                << "{\"module\":" << Agni::Support::JsonString(test.module)
                << ",\"name\":" << Agni::Support::JsonString(test.name)
                << ",\"expected_panic\":"
                << (test.expected_panic.empty()
                        ? "null"
                        : Agni::Support::JsonString(test.expected_panic))
                << ",\"serial\":" << (test.serial ? "true" : "false")
                << ",\"tags\":[";
      for (std::size_t ti = 0; ti < test.tags.size(); ++ti) {
        std::cout << (ti ? "," : "") << Agni::Support::JsonString(test.tags[ti]);
      }
      std::cout << "],\"status\":" << Agni::Support::JsonString(test.status)
                << ",\"message\":" << Agni::Support::JsonString(test.message)
                << ",\"stdout\":" << Agni::Support::JsonString(test.out)
                << ",\"stderr\":" << Agni::Support::JsonString(test.err) << '}';
      first = false;
    }
    std::cout << "],\"test_summary\":{\"passed\":" << passed
              << ",\"failed\":" << unit_tests.size() - passed - skipped
              << ",\"skipped\":" << skipped << ",\"filtered\":" << unit_filtered
              << '}';
  }
  if (bench_ran) {
    auto opt_num = [](const std::optional<double>& v) -> std::string {
      if (!v) {
        return "null";
      }
      std::ostringstream oss;
      oss << *v;
      return oss.str();
    };
    std::cout << ",\"bench_cases\":[";
    first = true;
    for (const auto& b : bench_cases) {
      std::cout << (first ? "" : ",")
                << "{\"module\":" << Agni::Support::JsonString(b.module)
                << ",\"name\":" << Agni::Support::JsonString(b.name)
                << ",\"samples\":" << b.samples
                << ",\"iters_per_sample\":" << b.iters_per_sample
                << ",\"median_ns\":" << b.median_ns
                << ",\"p95_ns\":" << b.p95_ns << ",\"min_ns\":" << b.min_ns
                << ",\"mad_ns\":" << b.mad_ns
                << ",\"mb_per_sec\":" << opt_num(b.mb_per_sec)
                << ",\"cpu_wall_ratio\":" << b.cpu_wall_ratio
                << ",\"ratio_median\":" << opt_num(b.ratio_median)
                << ",\"ratio_min\":" << opt_num(b.ratio_min)
                << ",\"ratio_max\":" << opt_num(b.ratio_max) << '}';
      first = false;
    }
    std::cout << ']';
  }
  if (!copied_artifacts.empty()) {
    std::cout << ",\"copied_artifacts\":[";
    for (std::size_t i = 0; i < copied_artifacts.size(); ++i) {
      std::cout << (i ? "," : "") << Agni::Support::JsonString(copied_artifacts[i]);
    }
    std::cout << ']';
  }
  if (graph && !graph->m_Warnings.empty()) {
    std::cout << ",\"warnings\":[";
    for (std::size_t i = 0; i < graph->m_Warnings.size(); ++i) {
      std::cout << (i ? "," : "") << Agni::Support::JsonString(graph->m_Warnings[i]);
    }
    std::cout << ']';
  }
  if (publish_summary) {
    std::cout
        << ",\"publish\":{\"name\":" << Agni::Support::JsonString(publish_summary->name)
        << ",\"version\":" << Agni::Support::JsonString(publish_summary->version)
        << ",\"registry\":" << Agni::Support::JsonString(publish_summary->registry)
        << ",\"archive_sha256\":"
        << Agni::Support::JsonString(publish_summary->archive_sha256)
        << ",\"tree_blake3\":" << Agni::Support::JsonString(publish_summary->tree_blake3)
        << ",\"uncompressed_bytes\":" << publish_summary->uncompressed_bytes
        << ",\"compressed_bytes\":" << publish_summary->compressed_bytes
        << ",\"dry_run\":" << (publish_summary->dry_run ? "true" : "false")
        << ",\"files\":[";
    for (std::size_t i = 0; i < publish_summary->files.size(); ++i) {
      std::cout << (i ? "," : "")
                << Agni::Support::JsonString(publish_summary->files[i]);
    }
    std::cout << "]}";
  }
  if (owners_listed) {
    std::cout << ",\"owners\":[";
    for (std::size_t i = 0; i < owners_list.size(); ++i) {
      std::cout << (i ? "," : "") << "{\"github_login\":"
                << Agni::Support::JsonString(owners_list[i].first)
                << ",\"added_at\":" << Agni::Support::JsonString(owners_list[i].second)
                << '}';
    }
    std::cout << ']';
  }
  if (upgrade_result) {
    std::cout << ",\"upgrade\":{\"current_version\":"
              << Agni::Support::JsonString(upgrade_result->current_version)
              << ",\"target_version\":"
              << Agni::Support::JsonString(upgrade_result->target_version)
              << ",\"tag_name\":" << Agni::Support::JsonString(upgrade_result->tag_name)
              << ",\"repo\":" << Agni::Support::JsonString(upgrade_result->repo)
              << ",\"asset\":" << Agni::Support::JsonString(upgrade_result->asset_name)
              << ",\"install_root\":"
              << Agni::Support::JsonString(upgrade_result->install_root)
              << ",\"check_only\":"
              << (upgrade_result->check_only ? "true" : "false")
              << ",\"update_available\":"
              << (upgrade_result->update_available ? "true" : "false")
              << ",\"upgraded\":"
              << (upgrade_result->upgraded ? "true" : "false")
              << ",\"forced\":" << (upgrade_result->forced ? "true" : "false")
              << '}';
  }
  if (migration.active) {
    std::cout << ",\"migrate_id\":"
              << Agni::Support::JsonString(migration.migrate_target)
              << ",\"dry_run\":" << (migration.dry_run ? "true" : "false")
              << ",\"applied_files\":" << migration.files_changed
              << ",\"applied_fixes\":" << migration.edits_applied
              << ",\"verified_empty_second_diff\":"
              << (migration.verified_empty_second_diff ? "true" : "false")
              << ",\"diff\":" << Agni::Support::JsonString(migration.unified_diff)
              << ",\"deferred\":[";
    for (std::size_t i = 0; i < migration.deferred.size(); ++i) {
      const auto& item = migration.deferred[i];
      std::cout << (i ? "," : "") << "{\"file\":" << Agni::Support::JsonString(item.file)
                << ",\"line\":" << item.line << ",\"column\":" << item.column
                << ",\"code\":" << Agni::Support::JsonString(item.code)
                << ",\"rule\":" << Agni::Support::JsonString(item.rule)
                << ",\"migration_id\":" << Agni::Support::JsonString(item.migration_id)
                << ",\"guide\":" << Agni::Support::JsonString(item.guide)
                << ",\"message\":" << Agni::Support::JsonString(item.message) << '}';
    }
    std::cout << ']';
  }
  std::cout << ",\"diagnostics\":[";
  if (!diagnostic.empty()) {
    std::cout << "{\"code\":" << Agni::Support::JsonString(diagnostic)
              << ",\"message\":" << Agni::Support::JsonString(message) << '}';
  }
  std::cout << "]}\n";
}

}  // namespace Agni::cli
