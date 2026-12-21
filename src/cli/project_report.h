#ifndef AGNI_SRC_CLI_PROJECT_REPORT_H_
#define AGNI_SRC_CLI_PROJECT_REPORT_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cli/project_options.h"
#include "diagnostic_render.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Subprocess.hpp"
#include "registry_source.hpp"
#include "target.hpp"
#include "upgrade.hpp"

namespace Agni::cli {
struct ProjectPhase {
  std::string name;
  double milliseconds;
  std::optional<bool> cache_hit;
};
// Each compilation owns its result. Parallel test workers merge these on
// the driver thread in input order.
struct CompileResult {
  std::optional<Agni::ProcessOutput> compiler;
  std::optional<Agni::ProcessOutput> program;
  std::vector<ProjectPhase> phases;
  std::vector<std::string> copied_artifacts;
  int exit_code = 0;
};

double ElapsedMilliseconds(std::chrono::steady_clock::time_point start);

struct TestResult {
  std::string path;
  int exit_code;
  std::string compiler_json, out, err;
  bool output_truncated = false;
};
// L3 (D639): one `test "name" { }` declaration's outcome.
struct UnitTestResult {
  std::string module, name, expected_panic, status, out, err, message;
  bool serial = false;
  std::vector<std::string> tags;
};
// VG (G1b): one `bench "name" (b: &mut test::Bencher) { }` measurement.
struct BenchCaseResult {
  std::string module, name;
  std::size_t samples = 0;
  std::uint64_t iters_per_sample = 0;
  double median_ns = 0, p95_ns = 0, min_ns = 0, mad_ns = 0,
         cpu_wall_ratio = 1.0;
  std::optional<double> mb_per_sec, ratio_median{}, ratio_min{}, ratio_max{};
};
struct DeferredMigrationItem {
  std::string file;
  std::size_t line = 0;
  std::size_t column = 0;
  std::string code;
  std::string rule;
  std::string migration_id;
  std::string guide;
  std::string message;
};
struct MigrationSummary {
  bool active = false;
  std::string migrate_target;
  bool dry_run = true;
  bool verified_empty_second_diff = false;
  std::size_t files_changed = 0;
  std::size_t edits_applied = 0;
  std::string unified_diff;
  std::vector<DeferredMigrationItem> deferred;
};
struct ProjectReport : ProjectReportOptions {
  bool color = false, quiet = false;
  std::optional<Agni::DiagnosticStyle> style;
  const Agni::TargetDescription* target = &Agni::host_target();
  std::vector<ProjectPhase> phases;
  std::optional<project::Graph> graph;
  std::optional<Agni::ProcessOutput> compiler, program;
  std::vector<TestResult> tests;
  std::vector<UnitTestResult> unit_tests;
  std::size_t unit_filtered = 0;
  bool unit_ran = false;
  std::vector<BenchCaseResult> bench_cases;
  bool bench_ran = false;
  std::vector<std::string> copied_artifacts;
  MigrationSummary migration;
  std::optional<project::PublishSummary> publish_summary;
  std::optional<project::UpgradeResult> upgrade_result;
  std::vector<std::pair<std::string, std::string>> owners_list;
  bool owners_listed = false;

  void Emit(int code, const std::string& diagnostic = {},
            const std::string& message = {}) const;
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_PROJECT_REPORT_H_
