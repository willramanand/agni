#ifndef AGNI_SRC_CLI_PROJECT_OPTIONS_H_
#define AGNI_SRC_CLI_PROJECT_OPTIONS_H_

#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "package/Error.hpp"

namespace Agni::cli {
struct ProjectRequest;

// Retained if an invalid flag interrupts parsing. Diagnostics must reflect the
// last format selected by the caller, even if no usable options were produced.
struct ProjectReportOptions {
  std::string command;
  bool json = false;
  bool locked = false;
  bool offline = false;
  bool suggest_usage = false;
};

struct ProjectBuildOptions {
  std::filesystem::path output, timings, panic_allowlist;
  std::vector<std::string> requested_features, deny_panic_from;
  std::string target, profile, opt_level, debug, lto, backend, sanitize;
  std::string error_limit, jobs, borrow_scale, cache_dir, build_dir, copy_to;
  bool release = false;
  bool no_default_features = false;
  bool all_features = false;
  // Disable the driver's own input-manifest no-op and forward to the compiler.
  bool no_incremental = false;
  bool verify_incremental = false;
  bool explain_cache = false;
  std::optional<bool> daemon_flag, dev_shared_deps_flag;
};

struct ProjectTestOptions {
  std::string jobs;
  std::vector<std::string> excludes, include_tags, exclude_tags;
  // Stop at the first failing unit test or tests/*.agni program.
  bool fail_fast = false;
  // Opt out of bundling compatible test programs in a single executable.
  bool separate_bins = false;
};

struct ProjectBenchOptions {
  std::filesystem::path save, ab;
  std::optional<double> max_ratio;
  bool dev = false;
};

struct ProjectCheckOptions {
  bool inspect_policy = false;
  bool lint_check = false;
  bool doc_check = false;
  bool check_conventions = false;
  bool check_tests = false;
  bool deny_warnings = false;
};

struct ProjectFixOptions {
  bool apply_flag = false;
  bool has_migrate = false;
  std::string migrate_target;
  std::set<std::string> codes;
  std::filesystem::path diagnostics_json_path;
};

struct ProjectGitOptions {
  std::string url, rev, tag, branch, version, subdir, package;
  bool has_url = false;
  bool has_rev = false;
  bool has_tag = false;
  bool has_branch = false;
  bool has_version = false;
  bool has_subdir = false;
  bool has_package = false;
};

struct ProjectRegistryOptions {
  std::string selector, login_token, yank_reason, owner_add_login,
      owner_remove_login;
  bool has_login_device = false;
  bool has_login_token = false;
  bool allow_dirty = false;
  bool yank_undo = false;
  bool owner_list = false;
};

struct ProjectUpgradeOptions {
  std::string repo, api_url;
  bool check = false;
  bool force = false;
  bool has_repo = false;
  bool has_api_url = false;
};

struct ProjectOptions {
  ProjectOptions() = default;
  [[nodiscard]] static std::expected<ProjectOptions, Project::Error> Parse(
      const ProjectRequest& invocation, ProjectReportOptions& report);

  // Command-specific checks follow help, version and target resolution.
  [[nodiscard]] std::expected<void, Project::Error> ValidateForCommand(
      const ProjectReportOptions& report) const;

  std::filesystem::path manifest, path, doc_out;
  std::vector<std::string> positional, program_arguments;
  std::string color_flag, diagnostic_style_flag, progress_flag, priority_flag;
  std::optional<DiagnosticVersion> diagnostics;
  bool library = false;
  bool open_site = false;
  bool passthrough = false;
  bool dry_run = false;
  bool quiet = false;
  bool verbose = false;
  // bind-c --vendor commits generated outputs under vendor/c-import.
  bool vendor = false;
  ProjectBuildOptions build;
  ProjectTestOptions test;
  ProjectBenchOptions bench;
  ProjectCheckOptions check;
  ProjectFixOptions fix;
  ProjectGitOptions git;
  ProjectRegistryOptions registry;
  ProjectUpgradeOptions upgrade;
};

}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_PROJECT_OPTIONS_H_
