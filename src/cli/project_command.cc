#include <cctype>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "cli/bench_runner.h"
#include "cli/clean_command.h"
#include "cli/cli_help.h"
#include "cli/compiler_transport.h"
#include "cli/doc_command.h"
#include "cli/fix_command.h"
#include "cli/package_command.h"
#include "cli/project_build.h"
#include "cli/project_options.h"
#include "cli/project_plan.h"
#include "cli/project_report.h"
#include "cli/project_request.h"
#include "cli/relay.h"
#include "cli/test_command.h"
#include "cli/test_inputs.h"
#include "config.hpp"
#include "diagnostic_render.hpp"
#include "lint_policy.hpp"
#include "package/discovery.h"
#include "package/error.h"
#include "package/features.h"
#include "package/package_graph.h"
#include "platform/environment.h"
#include "platform/process_tuning.h"
#include "progress.hpp"
#include "support/generated_source_tree.h"
#include "support/tool_name.h"
#include "target.hpp"

namespace crux::cli {
namespace {
namespace cp = crux::project;
namespace fs = std::filesystem;

struct ProjectEnvironment {
  static std::expected<ProjectEnvironment, cp::Error> Create(
      const ProjectOptions& options, ProjectReport& report) {
    if (options.quiet && options.verbose) {
      return std::unexpected(
          cp::Error("PKG0001", "--quiet and --verbose cannot be combined"));
    }
    ProjectEnvironment env;
    bool use_color = false;
    // Wave R6: remove once callees switch to Try*
    try {
      use_color = crux::resolve_color(options.color_flag, report.json);
      report.style = crux::resolve_diagnostic_style(
          options.diagnostic_style_flag, options.color_flag, report.json);
      const auto* style_name = crux::diagnostic_style_name(*report.style);
      report.color = use_color;
      report.quiet = options.quiet;
      if (report.command != "bench" || !options.priority_flag.empty()) {
        crux::SetProcessPriority(
            crux::ResolveProcessPriority(options.priority_flag));
      }
      // The terminal line is drawn on the console device: while a child runs,
      // this process's stderr points at the capture file (capture_process).
      const auto progress_mode =
          (options.quiet && options.progress_flag.empty())
              ? crux::progress::Mode::off
              : crux::progress::resolve(options.progress_flag, report.json)
                    .value_or(crux::progress::Mode::off);
      if (!crux::progress::start(progress_mode,
                                 progress_mode == crux::progress::Mode::tty)) {
        crux::progress::start(crux::progress::Mode::off);
      }
      // Compiler child inherits the decision (its stderr is captured, so it
      // cannot see the terminal).
      env.progress_environment = {
          {"AGNI_PROGRESS", crux::progress::enabled() ? "always" : "never"},
          {"AGNI_INTERNAL_PROGRESS_CONSOLE",
           crux::progress::mode() == crux::progress::Mode::tty ? "1" : ""}};
      env.diag_environment = {{"AGNI_COLOR", use_color ? "always" : "never"},
                              {"AGNI_DIAGNOSTIC_STYLE", style_name}};
    } catch (const cp::Error& e) {
      return std::unexpected(e);
    } catch (const std::exception& e) {
      return std::unexpected(cp::Error("PKG0002", e.what()));
    }
    return env;
  }

  std::vector<std::pair<std::string, std::string>> progress_environment;
  std::vector<std::pair<std::string, std::string>> diag_environment;
};

void RecoverDiagnosticStyle(const ProjectRequest& invocation,
                            ProjectReport& report) {
  if (!report.json && !report.style) {
    // An earlier invalid option may precede the display flags. Keep this
    // recovery off the successful path and never inspect arguments after the
    // separator.
    std::string_view color, style;
    for (std::size_t i = 2; i < invocation.arguments.size(); ++i) {
      const std::string_view arg(invocation.arguments[i]);
      if (arg == "--") {
        break;
      }
      if (arg.starts_with("--color=") &&
          crux::valid_color_value(arg.substr(8))) {
        color = arg.substr(8);
      } else if (arg.starts_with("--diagnostic-style=") &&
                 crux::valid_diagnostic_style(arg.substr(19))) {
        style = arg.substr(19);
      }
    }
    report.color = crux::resolve_color(color, false);
    report.style = crux::resolve_diagnostic_style(style, color, false);
  }
}

std::expected<void, cp::Error> SelectTarget(ProjectOptions& options,
                                             ProjectReport& report) {
  const auto* selected = crux::find_target(options.build.target);
  if (!selected) {
    return std::unexpected(
        cp::Error("PKG0901", "unknown target profile: " + options.build.target));
  }
  report.target = selected;
  const bool fuzz = report.command == "fuzz";
  const bool bench_cmd = report.command == "bench";
  if (bench_cmd && !options.bench.dev && options.build.profile.empty()) {
    options.build.release = true;
  }
  if ((report.command == "build" || report.command == "run" ||
       report.command == "test" || bench_cmd || fuzz) &&
      !crux::native_target_available(*selected)) {
    return std::unexpected(cp::Error(
        "PKG0901", "target is unavailable in this native host toolchain: " +
                       options.build.target));
  }
  return options.ValidateForCommand(report);
}

std::expected<fs::path, cp::Error> CustomCacheRoot(
    const ProjectOptions& options) {
  std::string effective_cache_dir = options.build.cache_dir;
  if (effective_cache_dir.empty()) {
    if (const auto env_cache = crux::AgniEnv("CACHE_DIR");
        env_cache && !env_cache->empty()) {
      effective_cache_dir = *env_cache;
    }
  }
  if (effective_cache_dir.empty()) {
    return fs::path();
  }
  std::error_code ec;
  const auto abs = fs::absolute(effective_cache_dir, ec);
  if (ec) {
    return std::unexpected(
        cp::Error("PKG0002", "cannot resolve cache directory path"));
  }
  return abs.lexically_normal();
}

struct FuzzTarget {
  std::string target, directory;
};

std::expected<FuzzTarget, cp::Error> ResolveFuzzTarget(ProjectOptions& options,
                                                       bool fuzz) {
  FuzzTarget result;
  // Slice 5e (D518): a fuzzer build has no `main` (libFuzzer owns it) and needs
  // a target, so fuzzer sets build only through `agni fuzz`; `agni fuzz` takes
  // only fuzzer sets.
  const bool fuzzer_flag =
      options.build.sanitize.find("fuzzer") != std::string::npos;
  if (fuzzer_flag && !fuzz) {
    return std::unexpected(cp::Error(
        "PKG0001", "fuzzer sanitizer sets build only through `" +
                       std::string(crux::tool_name) + " fuzz MODULE::FN`"));
  }
  if (fuzz && !options.build.sanitize.empty() && !fuzzer_flag) {
    return std::unexpected(
        cp::Error("PKG0001",
                  std::string(crux::tool_name) +
                      " fuzz takes --sanitize=fuzzer or address,fuzzer"));
  }
  if (fuzz) {
    // `<module>::<fn>` of identifier characters (it names a directory under
    // target/fuzz). The directory name spells each `::` as `.` (`:` is not a
    // Windows file name char).
    const auto& name =
        options.positional.size() == 1 ? options.positional[0] : std::string();
    for (size_t k = 0; k < name.size(); ++k) {
      const bool scope = name.compare(k, 2, "::") == 0;
      result.directory += scope ? '.' : name[k];
      k += scope ? 1 : 0;
    }
    bool valid = result.directory.find('.') != std::string::npos &&
                 result.directory.front() != '.' &&
                 result.directory.back() != '.' &&
                 result.directory.find("..") == std::string::npos;
    for (char c : result.directory) {
      valid = valid && (std::isalnum(static_cast<unsigned char>(c)) ||
                        c == '_' || c == '.');
    }
    if (!valid) {
      return std::unexpected(
          cp::Error("PKG0001", "fuzz requires one target MODULE::FN"));
    }
    result.target = name;
    options.positional.clear();
  }

  return result;
}

std::expected<int, cp::Error> InspectPolicy(const ProjectOptions& options,
                                            const ProjectReport& report) {
  fs::path root;
  bool virtual_ws = false;
  // Wave R6: remove once callees switch to Try*
  try {
    root = cp::Discover(options.manifest);
    virtual_ws = cp::VirtualWorkspaceRoot(root);
  } catch (const cp::Error& e) {
    return std::unexpected(e);
  } catch (const std::exception& e) {
    return std::unexpected(cp::Error("PKG0002", e.what()));
  }
  std::error_code ec;
  fs::path file;
  if (options.positional.empty()) {
    file = root / "agni.toml";
  } else {
    const auto abs = fs::absolute(options.positional[0], ec);
    if (ec) {
      return std::unexpected(
          cp::Error("PKG0001",
                    "policy source must be an existing .agni file in this "
                    "project"));
    }
    file = fs::weakly_canonical(abs, ec);
    if (ec) {
      return std::unexpected(
          cp::Error("PKG0001",
                    "policy source must be an existing .agni file in this "
                    "project"));
    }
  }
  const auto relative = file.lexically_relative(root);
  if (relative.empty() || *relative.begin() == ".." ||
      !fs::is_regular_file(file, ec) ||
      (!options.positional.empty() && file.extension() != ".agni")) {
    return std::unexpected(
        cp::Error("PKG0001",
                  "policy source must be an existing .agni file in this "
                  "project"));
  }
  crux::LintResolver resolver(virtual_ws ? fs::path{} : root,
                              cp::kGeneratedSourceTree);
  const auto policy = resolver.try_resolve(file);
  if (!policy) {
    return std::unexpected(
        cp::Error("PKG0001", "invalid lint policy: " + policy.error()));
  }
  const auto description =
      crux::describe_lint_policy(**policy, file, report.json);
  if (!description) {
    return std::unexpected(
        cp::Error("PKG0001", "invalid lint policy: " + description.error()));
  }
  std::cout << *description;
  return 0;
}

std::expected<int, cp::Error> RunFix(const ProjectBuild& build,
                                     const cp::FeatureSets& feature_sets,
                                     ProjectReport& report) {
  const auto& options = build.options;
  const auto& root = build.root;
  std::string fix_cpu;
  std::vector<std::string> fix_target_features;
  for (const auto& [id, package] : report.graph->packages) {
    const bool root_pkg = id == report.graph->entry;
    if (!root_pkg &&
        (!package.cpus.empty() || !package.target_features.empty())) {
      return std::unexpected(project::Error(
          "PKG0001", "[target.*] cpu / features are root package only; "
                         "dependency " +
                         package.name + " sets them"));
    }
    if (const auto found = package.cpus.find(build.selected.name);
        root_pkg && found != package.cpus.end()) {
      fix_cpu = found->second;
    }
    if (const auto found = package.target_features.find(build.selected.name);
        root_pkg && found != package.target_features.end()) {
      fix_target_features = found->second;
    }
  }
  const FixRequest fixes{
      .root = root,
      .graph = *report.graph,
      .feature_sets = feature_sets,
      .profile_chain = build.profile_chain,
      .custom_cache_root = build.custom_cache_root,
      .custom_cache = !build.custom_cache_root.empty(),
      .selected = build.selected,
      .build = options.build,
      .cpu = fix_cpu,
      .target_features = fix_target_features,
      .priority_flag = options.priority_flag,
      .diag_environment = build.transport.diag_environment,
  };
  if (options.fix.has_migrate) {
    return fixes.RunMigration(options.fix, report);
  }
  std::vector<project::Graph> fix_test_graphs;
  project::FeatureSets fix_test_feature_sets = feature_sets;
  if (options.check.check_tests) {
    const auto test_files = CollectTestPrograms(root);
    if (!test_files.empty()) {
      const TestPackage tests(*report.graph);
      tests.AddFeatures(fix_test_feature_sets);
      for (const auto& file : test_files) {
        fix_test_graphs.push_back(tests.GraphFor(file));
      }
    }
  }
  return fixes.RunFix(options.dry_run, options.fix.codes,
                      options.check.check_tests, fix_test_graphs,
                      fix_test_feature_sets, report);
}

std::expected<int, cp::Error> CompileProject(const ProjectBuild& project_build,
                                             const cp::FeatureSets& feature_sets,
                                             bool check_or_lint,
                                             ProjectReport& report) {
  const auto& options = project_build.options;
  const auto code_res = project_build.CompilePrimary(
      report, feature_sets, options.build.output,
      options.check.check_tests ? CompileKind::kUnitTests
                                : CompileKind::kProgram);
  if (!code_res) {
    return std::unexpected(code_res.error());
  }
  int code = *code_res;
  std::string check_fail_diag, check_fail_msg;
  if (code == 0 && check_or_lint &&
      (options.check.check_tests || options.check.lint_check)) {
    const auto test_files = CollectTestPrograms(project_build.root);
    if (!test_files.empty()) {
      const TestPackage tests(*report.graph);
      cp::FeatureSets test_feature_sets = feature_sets;
      tests.AddFeatures(test_feature_sets);
      if (!report.json && report.compiler) {
        crux::cli::Relay(std::cout, report.compiler->out);
        crux::cli::Relay(std::cerr, report.compiler->err);
        report.compiler.reset();
      }
      for (const auto& file : test_files) {
        auto test_graph = tests.GraphFor(file);
        auto res_exp = project_build.Compile(
            {.graph = test_graph,
             .active_features = test_feature_sets,
             .destination = {}});
        if (!res_exp) {
          return std::unexpected(res_exp.error());
        }
        auto res = std::move(*res_exp);
        const int test_code = res.exit_code;
        std::error_code rel_ec;
        const std::string rel_path =
            fs::relative(file, project_build.root, rel_ec).generic_string();
        if (!report.json && res.compiler) {
          crux::cli::Relay(std::cout, res.compiler->out);
          crux::cli::Relay(std::cerr, res.compiler->err);
        }
        report.phases.insert(report.phases.end(),
                             std::make_move_iterator(res.phases.begin()),
                             std::make_move_iterator(res.phases.end()));
        report.tests.push_back({rel_path, test_code,
                                res.compiler ? res.compiler->out : "", "",
                                res.compiler ? res.compiler->err : "",
                                res.compiler && res.compiler->truncated});
        if (test_code != 0 && code == 0) {
          code = test_code;
          check_fail_diag = "PKG0010";
          check_fail_msg = "test check failed: " + file.filename().string();
          if (report.json && res.compiler) {
            report.compiler = std::move(res.compiler);
          }
        }
      }
    }
  }
  if (code == 0) {
    bool violations = false;
    // Wave R6: remove once callees switch to Try*
    try {
      violations = EmitConventionViolations(project_build, feature_sets, report);
    } catch (const cp::Error& e) {
      return std::unexpected(e);
    } catch (const std::exception& e) {
      return std::unexpected(cp::Error("PKG0002", e.what()));
    }
    if (violations) {
      return 1;
    }
  }
  report.Emit(code, check_fail_diag, check_fail_msg);
  return code;
}

std::expected<int, cp::Error> Execute(
    const ProjectRequest& invocation, const ProjectEnvironment& environment,
    const ProjectOptions& options, const ProjectPlan& plan,
    const fs::path& custom_cache_root, const FuzzTarget& fuzz,
    const std::string& test_filter, bool check_or_lint, ProjectReport& report) {
  const auto& feature_sets = plan.feature_sets;
  const auto& root = plan.root;
  const auto& profile_chain = plan.profile_chain;
  std::mutex verbose_mu;
  const CompilerTransport transport{
      .compiler = plan.compiler,
      .started = invocation.started,
      .progress_environment = environment.progress_environment,
      .diag_environment = environment.diag_environment,
      .daemon_flag = options.build.daemon_flag,
      .verbose = options.verbose && !report.json,
      .explain_cache = options.build.explain_cache,
      .verbose_mu = verbose_mu,
  };
  const ProjectBuild project_build{
      .options = options,
      .package_graph = *report.graph,
      .command = report.command,
      .json = report.json,
      .checking = check_or_lint || plan.library_build,
      .strict_build = plan.strict_build,
      .root = root,
      .custom_cache_root = custom_cache_root,
      .effective_build_root = plan.effective_build_root,
      .effective_copy_to = plan.effective_copy_to,
      .profile_chain = profile_chain,
      .selected = *report.target,
      .project_links = plan.project_links,
      .cs_build = plan.cs_build,
      .interop_libraries = plan.interop_libraries,
      .interop_archives = plan.interop_archives,
      .integration = plan.integration ? &*plan.integration : nullptr,
      .fuzz_directory = fuzz.directory,
      .fuzz_target = fuzz.target,
      .transport = transport,
  };
  if (report.command == "doc") {
    // Wave R6: remove once callees switch to Try*
    try {
      return RunDocCommand(project_build, feature_sets, report);
    } catch (const cp::Error& e) {
      return std::unexpected(e);
    } catch (const std::exception& e) {
      return std::unexpected(cp::Error("PKG0002", e.what()));
    }
  }
  if (report.command == "test") {
    return RunTestCommand(report, project_build, feature_sets, test_filter);
  }
  if (report.command == "bench") {
    return RunBenchmarks(report, project_build, feature_sets, test_filter);
  }
  if (report.command == "fix") {
    return RunFix(project_build, feature_sets, report);
  }
  return CompileProject(project_build, feature_sets, check_or_lint, report);
}
}  // namespace

int RunProject(const ProjectRequest& invocation) {
  const crux::progress::Session
      progress_session;  // every exit clears the progress line
  ProjectReport report;
  report.command = invocation.Command();
  report.json = invocation.WantsJson();
  const bool check_or_lint =
      report.command == "check" || report.command == "lint";
  auto emit_error = [&](const cp::Error& error) {
    RecoverDiagnosticStyle(invocation, report);
    report.Emit(1, error.code, error.what());
    return 1;
  };
  auto options_res = ProjectOptions::Parse(invocation, report);
  if (!options_res) {
    return emit_error(options_res.error());
  }
  ProjectOptions options = std::move(*options_res);
  if (report.command == "help" || report.command == "--help" ||
      report.command == "-h") {
    crux::PrintCliHelp(report.json ? "never" : options.color_flag);
    return 0;
  }
  auto env_res = ProjectEnvironment::Create(options, report);
  if (!env_res) {
    return emit_error(env_res.error());
  }
  const ProjectEnvironment environment = std::move(*env_res);
  if (report.command == "--version") {
    std::cout << "agni " CRUX_COMPILER_VERSION "\n";
    return 0;
  }
  if (const auto ok = SelectTarget(options, report); !ok) {
    return emit_error(ok.error());
  }
  auto cache_res = CustomCacheRoot(options);
  if (!cache_res) {
    return emit_error(cache_res.error());
  }
  const auto custom_cache_root = std::move(*cache_res);
  auto fuzz_res = ResolveFuzzTarget(options, report.command == "fuzz");
  if (!fuzz_res) {
    return emit_error(fuzz_res.error());
  }
  const auto fuzz = std::move(*fuzz_res);
  const auto pkg_res = RunPackageCommand(options, report);
  if (!pkg_res) {
    return emit_error(pkg_res.error());
  }
  if (*pkg_res) {
    return 0;
  }
  if (report.command == "clean") {
    if (!options.positional.empty()) {
      return emit_error(cp::Error("PKG0001", "clean takes no positional arguments"));
    }
    const auto clean_res =
        RunCleanCommand(options.manifest, options.build.build_dir, report);
    if (!clean_res) {
      return emit_error(clean_res.error());
    }
    return *clean_res;
  }
  static const std::set<std::string> kGraphCommands = {
      "fetch", "check", "lint", "fix", "build", "run",
      "test",  "bench", "plan", "doc", "fuzz"};
  if (report.command == "bind-c" && !options.vendor) {
    return emit_error(cp::Error(
        "PKG0001", std::string(crux::tool_name) + " bind-c project mode is " +
                       std::string(crux::tool_name) + " bind-c --vendor"));
  }
  // L3 (D639): `agni test [FILTER]` runs the tests whose name contains
  // FILTER.
  std::string test_filter;
  if ((report.command == "test" || report.command == "bench") &&
      options.positional.size() == 1) {
    test_filter = options.positional[0];
    options.positional.clear();
  }
  if (options.check.inspect_policy && options.positional.size() <= 1) {
    const auto policy_res = InspectPolicy(options, report);
    if (!policy_res) {
      return emit_error(policy_res.error());
    }
    return *policy_res;
  }
  if ((!kGraphCommands.contains(report.command) && !options.vendor) ||
      !options.positional.empty()) {
    report.suggest_usage = true;
    return emit_error(cp::Error("PKG0901", "command is not implemented; consult " +
                                               std::string(crux::tool_name) +
                                               " capabilities"));
  }
  auto plan_res =
      ProjectPlan::Create(options, report, custom_cache_root, check_or_lint);
  if (!plan_res) {
    return emit_error(plan_res.error());
  }
  const ProjectPlan plan = std::move(*plan_res);
  if (plan.action == ProjectAction::kComplete) {
    report.Emit(0);
    return 0;
  }
  const auto exec_res =
      Execute(invocation, environment, options, plan, custom_cache_root, fuzz,
              test_filter, check_or_lint, report);
  if (!exec_res) {
    return emit_error(exec_res.error());
  }
  return *exec_res;
}
}  // namespace crux::cli
