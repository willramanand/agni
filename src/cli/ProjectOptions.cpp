#include "cli/ProjectOptions.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "cli/ProjectRequest.hpp"
#include "diagnostic_index.hpp"
#include "diagnostic_render.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "noop.hpp"
#include "package/Error.hpp"
#include "package/PanicPolicy.hpp"
#include "platform/Environment.hpp"
#include "platform/ProcessTuning.hpp"
#include "progress.hpp"
#include "support/count/ParseCount.hpp"
#include "target.hpp"

namespace Agni::cli {
namespace {
bool ValidTestTag(std::string_view tag) {
  if (tag.empty() || tag.size() > 64) {
    return false;
  }
  return std::all_of(tag.begin(), tag.end(), [](unsigned char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '-';
  });
}
}  // namespace

std::expected<ProjectOptions, Project::Error> ProjectOptions::Parse(
    const ProjectRequest& invocation, ProjectReportOptions& report) {
  ProjectOptions opts;
  std::error_code ec;
  const auto cwd = std::filesystem::current_path(ec);
  if (ec) {
    return std::unexpected(
        Project::Error("PKG0002", "cannot determine current directory: " +
                                      ec.message()));
  }
  opts.manifest = cwd;
  const auto argc = static_cast<int>(invocation.arguments.size());
  const auto* argv = invocation.arguments.data();
  const bool is_lint_command = report.command == "lint";
  const bool check_or_lint = report.command == "check" || is_lint_command;
  opts.check.lint_check = is_lint_command;
  opts.build.target = host_target().name;
  // Verification must also bypass the in-process no-op to detect stale hits.
  const auto verify_environment =
      TryAgniEnv("VERIFY_INCREMENTAL").value_or(std::nullopt).value_or("");
  opts.build.verify_incremental =
      !verify_environment.empty() && verify_environment != "0";
  const auto fail = [](const std::string& msg)
      -> std::unexpected<Project::Error> {
    return std::unexpected(Project::Error("PKG0001", msg));
  };
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--") {
      // Preserve each remaining argument verbatim for the program or libFuzzer.
      opts.passthrough = true;
      opts.program_arguments.assign(argv + i + 1, argv + argc);
      break;
    }
    auto value = [&]() -> std::expected<std::string, Project::Error> {
      if (i + 1 == argc) {
        report.suggest_usage = true;
        return fail("missing value after " + arg);
      }
      return std::string(argv[++i]);
    };
    if (arg == "--format") {
      const auto format = value();
      if (!format) {
        return std::unexpected(format.error());
      }
      if (*format != "json" && *format != "human") {
        return fail("supported formats are human and json");
      }
      report.json = *format == "json";
    } else if (arg == "--diagnostics-version") {
      const auto raw = value();
      if (!raw) {
        return std::unexpected(raw.error());
      }
      const auto requested = Agni::ParseDiagnosticVersion(*raw);
      if (!requested || opts.diagnostics) {
        return fail("specify --diagnostics-version once with 1.1 or 1.2");
      }
      opts.diagnostics = requested;
    } else if (arg == "--json") {
      report.json = true;
    } else if (arg == "--dev") {
      opts.bench.dev = true;
    } else if (arg == "--save") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.bench.save = *val;
    } else if (arg == "--ab") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.bench.ab = *val;
    } else if (arg == "--max-ratio") {
      const auto s_val = value();
      if (!s_val) {
        return std::unexpected(s_val.error());
      }
      errno = 0;
      char* end = nullptr;
      const double r = std::strtod(s_val->c_str(), &end);
      if (s_val->empty() || errno == ERANGE ||
          end != s_val->c_str() + s_val->size() || !(r > 0.0)) {
        return fail("--max-ratio takes a positive number");
      }
      opts.bench.max_ratio = r;
    } else if (arg == "--manifest-path") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.manifest = *val;
    } else if (arg == "--locked") {
      report.locked = true;
    } else if (arg == "--offline") {
      report.offline = true;
    } else if (arg == "--release") {
      opts.build.release = true;
    } else if (arg == "--profile") {
      // H5.3a: dev, release or a root [profile.<name>] (resolved once the graph
      // loads).
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.build.profile = *val;
      if (!Agni::valid_build_name(opts.build.profile)) {
        return fail("--profile takes a profile name");
      }
      if (opts.build.profile == "release") {
        opts.build.release = true;
      }
    } else if (arg == "--features") {
      // H5.3a: comma-separated root package features (validated against
      // [features]).
      const auto list = value();
      if (!list) {
        return std::unexpected(list.error());
      }
      for (std::size_t at = 0; at <= list->size();) {
        const auto comma = std::min(list->find(',', at), list->size());
        opts.build.requested_features.push_back(list->substr(at, comma - at));
        if (!Agni::valid_build_name(opts.build.requested_features.back()) ||
            opts.build.requested_features.size() > Agni::max_build_features) {
          return fail("--features takes comma-separated feature names");
        }
        at = comma + 1;
      }
    } else if (arg == "--no-default-features") {
      opts.build.no_default_features = true;
    } else if (arg == "--all-features") {
      opts.build.all_features = true;
    } else if (arg == "--debug" || arg.starts_with("--debug=")) {
      // H1.3a: `--debug` = full; the flag wins over the manifest profile.
      opts.build.debug = arg == "--debug" ? "full" : arg.substr(8);
      if (opts.build.debug != "none" && opts.build.debug != "lines" &&
          opts.build.debug != "full") {
        return fail("--debug takes none, lines or full");
      }
    } else if (arg.starts_with("--opt-level=")) {
      opts.build.opt_level = arg.substr(12);
      if (opts.build.opt_level != "0" && opts.build.opt_level != "1" &&
          opts.build.opt_level != "2" && opts.build.opt_level != "3") {
        return fail("--opt-level takes 0, 1, 2 or 3");
      }
    } else if (arg.starts_with("--lto=")) {
      opts.build.lto = arg.substr(6);
      if (opts.build.lto != "off" && opts.build.lto != "full" &&
          opts.build.lto != "thin") {
        return fail("--lto takes off, full or thin");
      }
    } else if (arg.starts_with("--backend=")) {
      opts.build.backend = arg.substr(10);
      if (opts.build.backend != "auto" && opts.build.backend != "fast" &&
          opts.build.backend != "llvm") {
        return fail("--backend takes auto, fast or llvm");
      }
    } else if (arg.starts_with("--sanitize=")) {
      // H1.5 slice 5c (D515): a compiler sanitizer set name or `none` (off);
      // wins over the manifest profile. The compiler validates the selected
      // sets (E0816); value never echoed.
      const auto set = Agni::sanitizer_set(std::string_view(arg).substr(11));
      if (!set && arg.substr(11) != "none") {
        return fail("--sanitize takes " + Agni::sanitizer_choices(true, false));
      }
      opts.build.sanitize = set ? *set : std::string("none");
    } else if (arg == "--vendor" && report.command == "bind-c" && i == 2) {
      opts.vendor = true;
    } else if (arg.starts_with("--deny-panic-from=")) {
      for (std::size_t at = 18; at <= arg.size();) {
        const auto comma = std::min(arg.find(',', at), arg.size());
        auto symbol = arg.substr(at, comma - at);
        at = comma + 1;
        if (!Project::ValidCSymbol(symbol) ||
            opts.build.deny_panic_from.size() >= Project::k_MaxPanicEntries) {
          return fail("--deny-panic-from takes at most " +
                      std::to_string(Project::k_MaxPanicEntries) +
                      " comma-separated `export C fn` symbols");
        }
        if (std::find(opts.build.deny_panic_from.begin(),
                      opts.build.deny_panic_from.end(),
                      symbol) == opts.build.deny_panic_from.end()) {
          opts.build.deny_panic_from.push_back(std::move(symbol));
        }
      }
    } else if (arg.starts_with("--panic-allowlist=")) {
      if (arg.size() == 18) {
        return fail("--panic-allowlist takes a file");
      }
      const auto abs = std::filesystem::absolute(arg.substr(18), ec);
      if (ec) {
        return std::unexpected(
            Project::Error("PKG0002", "cannot resolve --panic-allowlist path"));
      }
      opts.build.panic_allowlist = abs;
    } else if (arg == "--lib") {
      opts.library = true;
    } else if (arg == "--target") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.build.target = *val;
    } else if (arg == "--error-limit") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.build.error_limit = *val;
      if (!Agni::ParseCount(opts.build.error_limit)) {
        return fail("--error-limit takes a decimal count (0 = unlimited)");
      }
    } else if (arg == "--no-incremental") {
      opts.build.no_incremental = true;
    } else if (arg == "--explain-cache") {
      opts.build.explain_cache = true;
    } else if (arg == "--fail-fast") {
      opts.test.fail_fast = true;
    } else if (arg == "--separate-test-bins") {
      opts.test.separate_bins = true;
    } else if (arg == "--daemon") {
      opts.build.daemon_flag = true;
    } else if (arg == "--no-daemon") {
      opts.build.daemon_flag = false;
    } else if (arg == "--dev-shared-deps") {
      opts.build.dev_shared_deps_flag = true;
    } else if (arg == "--no-dev-shared-deps") {
      opts.build.dev_shared_deps_flag = false;
    } else if (arg == "--verify-incremental") {
      opts.build.verify_incremental = true;
    } else if (arg == "--borrow-work-scale") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.build.borrow_scale = *val;
      if (!Agni::ParseCount(opts.build.borrow_scale)) {
        return fail(
            "--borrow-work-scale takes a decimal multiplier (0 = unlimited)");
      }
    } else if (arg == "-j") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.build.jobs = *val;
      const auto count = Agni::ParseCount(opts.build.jobs);
      if (!count || *count == 0) {
        return fail("-j takes a positive decimal thread count");
      }
    } else if (arg == "--test-jobs" || arg.starts_with("--test-jobs=")) {
      if (arg == "--test-jobs") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.test.jobs = *val;
      } else {
        opts.test.jobs = arg.substr(12);
      }
      const auto count = Agni::ParseCount(opts.test.jobs);
      if (!count || *count == 0) {
        return fail("--test-jobs takes a positive decimal thread count");
      }
    } else if (arg == "--exclude" || arg.starts_with("--exclude=")) {
      std::string excluded;
      if (arg == "--exclude") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        excluded = *val;
      } else {
        excluded = arg.substr(10);
      }
      if (excluded.empty()) {
        return fail("--exclude takes a non-empty filter");
      }
      opts.test.excludes.push_back(excluded);
    } else if (arg == "--tag" || arg.starts_with("--tag=") ||
               arg == "--exclude-tag" || arg.starts_with("--exclude-tag=")) {
      const bool excluding =
          arg == "--exclude-tag" || arg.starts_with("--exclude-tag=");
      const auto eq = arg.find('=');
      std::string raw;
      if (eq == std::string::npos) {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        raw = *val;
      } else {
        raw = arg.substr(eq + 1);
      }
      if (!excluding && report.command == "add") {
        opts.git.tag = raw;
        opts.git.has_tag = true;
        continue;
      }
      if (raw.empty()) {
        return fail(std::string(excluding ? "--exclude-tag" : "--tag") +
                    " takes comma-separated tag names");
      }
      auto& dest = excluding ? opts.test.exclude_tags : opts.test.include_tags;
      for (std::size_t at = 0; at <= raw.size();) {
        const auto comma = std::min(raw.find(',', at), raw.size());
        const auto tag = raw.substr(at, comma - at);
        if (!ValidTestTag(tag)) {
          return fail(std::string(excluding ? "--exclude-tag" : "--tag") +
                      " takes comma-separated tags (1-64 ASCII a-z, "
                      "A-Z, 0-9, _, ., -)");
        }
        dest.push_back(tag);
        at = comma + 1;
      }
    } else if (arg == "-o") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.build.output = *val;
    } else if (arg == "--cache-dir") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.build.cache_dir = *val;
      if (opts.build.cache_dir.empty()) {
        return fail("--cache-dir takes a directory");
      }
    } else if (arg == "--build-dir" || arg.starts_with("--build-dir=")) {
      if (arg == "--build-dir") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.build.build_dir = *val;
      } else {
        opts.build.build_dir = arg.substr(12);
      }
      if (opts.build.build_dir.empty()) {
        return fail("--build-dir takes a directory");
      }
    } else if (arg == "--copy-to" || arg.starts_with("--copy-to=")) {
      if (arg == "--copy-to") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.build.copy_to = *val;
      } else {
        opts.build.copy_to = arg.substr(10);
      }
      if (opts.build.copy_to.empty()) {
        return fail("--copy-to takes a directory");
      }
    } else if (arg == "--timings") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.build.timings = *val;
    } else if (arg == "--path") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.path = *val;
    } else if (arg == "--git" || arg.starts_with("--git=")) {
      if (arg == "--git") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.git.url = *val;
      } else {
        opts.git.url = arg.substr(6);
      }
      opts.git.has_url = true;
    } else if (arg == "--rev" || arg.starts_with("--rev=")) {
      if (arg == "--rev") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.git.rev = *val;
      } else {
        opts.git.rev = arg.substr(6);
      }
      opts.git.has_rev = true;
    } else if (arg == "--branch" || arg.starts_with("--branch=")) {
      if (arg == "--branch") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.git.branch = *val;
      } else {
        opts.git.branch = arg.substr(9);
      }
      opts.git.has_branch = true;
    } else if (arg == "--version" || arg.starts_with("--version=")) {
      if (arg == "--version") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.git.version = *val;
      } else {
        opts.git.version = arg.substr(10);
      }
      opts.git.has_version = true;
    } else if (arg == "--subdir" || arg.starts_with("--subdir=")) {
      if (arg == "--subdir") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.git.subdir = *val;
      } else {
        opts.git.subdir = arg.substr(9);
      }
      opts.git.has_subdir = true;
    } else if (arg == "--package" || arg.starts_with("--package=")) {
      if (arg == "--package") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.git.package = *val;
      } else {
        opts.git.package = arg.substr(10);
      }
      opts.git.has_package = true;
    } else if (arg == "--out") {
      const auto val = value();
      if (!val) {
        return std::unexpected(val.error());
      }
      opts.doc_out = *val;
    } else if (arg == "--open") {
      opts.open_site = true;
    } else if (arg == "--policy" && is_lint_command) {
      opts.check.inspect_policy = true;
    } else if (arg == "--lint") {
      opts.check.lint_check = true;
    } else if (arg == "--deny-warnings") {
      opts.check.deny_warnings = true;
    } else if (arg == "--doc-check") {
      opts.check.doc_check = true;
    } else if (arg == "--check-conventions") {
      opts.check.check_conventions = true;
    } else if (arg == "--test") {
      opts.check.check_tests = true;
    } else if (arg == "--dry-run") {
      opts.dry_run = true;
    } else if (arg == "--allow-dirty") {
      opts.registry.allow_dirty = true;
    } else if (arg == "--registry" || arg.starts_with("--registry=")) {
      if (arg == "--registry") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.registry.selector = *val;
      } else {
        opts.registry.selector = arg.substr(11);
      }
      if (opts.registry.selector.empty()) {
        return fail("--registry takes a registry URL or name");
      }
    } else if (arg == "--device") {
      opts.registry.has_login_device = true;
    } else if (arg == "--token" || arg.starts_with("--token=")) {
      opts.registry.has_login_token = true;
      if (arg.starts_with("--token=")) {
        opts.registry.login_token = arg.substr(8);
      } else if (i + 1 < argc &&
                 !std::string_view(argv[i + 1]).starts_with('-')) {
        opts.registry.login_token = argv[++i];
      }
    } else if (arg == "--undo") {
      opts.registry.yank_undo = true;
    } else if (arg == "--reason" || arg.starts_with("--reason=")) {
      if (arg == "--reason") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.registry.yank_reason = *val;
      } else {
        opts.registry.yank_reason = arg.substr(9);
      }
    } else if (arg == "--add" || arg.starts_with("--add=")) {
      if (arg == "--add") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.registry.owner_add_login = *val;
      } else {
        opts.registry.owner_add_login = arg.substr(6);
      }
    } else if (arg == "--remove" || arg.starts_with("--remove=")) {
      if (arg == "--remove") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.registry.owner_remove_login = *val;
      } else {
        opts.registry.owner_remove_login = arg.substr(9);
      }
    } else if (arg == "--list") {
      opts.registry.owner_list = true;
    } else if (arg == "--check") {
      opts.upgrade.check = true;
    } else if (arg == "--force") {
      opts.upgrade.force = true;
    } else if (arg == "--repo" || arg.starts_with("--repo=")) {
      if (arg == "--repo") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.upgrade.repo = *val;
      } else {
        opts.upgrade.repo = arg.substr(7);
      }
      opts.upgrade.has_repo = true;
    } else if (arg == "--api-url" || arg.starts_with("--api-url=")) {
      if (arg == "--api-url") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.upgrade.api_url = *val;
      } else {
        opts.upgrade.api_url = arg.substr(10);
      }
      opts.upgrade.has_api_url = true;
    } else if (arg == "--apply" || arg == "--no-dry-run") {
      opts.fix.apply_flag = true;
    } else if (arg == "--migrate" || arg.starts_with("--migrate=")) {
      opts.fix.has_migrate = true;
      if (arg == "--migrate") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.fix.migrate_target = *val;
      } else {
        opts.fix.migrate_target = arg.substr(10);
      }
    } else if (arg == "--code" || arg.starts_with("--code=")) {
      std::string raw;
      if (arg == "--code") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        raw = *val;
      } else {
        raw = arg.substr(7);
      }
      if (raw.empty()) {
        return fail("--code takes one or more diagnostic codes");
      }
      std::size_t pos = 0;
      while (true) {
        const std::size_t comma = raw.find(',', pos);
        const std::string_view part =
            comma == std::string::npos
                ? std::string_view(raw).substr(pos)
                : std::string_view(raw).substr(pos, comma - pos);
        if (part.empty()) {
          return fail("empty diagnostic code in --code");
        }
        const auto explained = Agni::explain_diagnostic(part);
        if (!explained) {
          return fail("unknown diagnostic code '" + std::string(part) +
                      "' in --code");
        }
        opts.fix.codes.insert(std::string(explained->code));
        if (comma == std::string::npos) {
          break;
        }
        pos = comma + 1;
      }
    } else if (arg == "--diagnostics-json" ||
               arg.starts_with("--diagnostics-json=")) {
      if (arg == "--diagnostics-json") {
        const auto val = value();
        if (!val) {
          return std::unexpected(val.error());
        }
        opts.fix.diagnostics_json_path = *val;
      } else {
        opts.fix.diagnostics_json_path = arg.substr(19);
      }
    } else if (arg == "-q" || arg == "--quiet") {
      opts.quiet = true;
    } else if (arg == "-v" || arg == "--verbose") {
      opts.verbose = true;
    } else if (arg.starts_with("--color=")) {
      opts.color_flag = arg.substr(8);
      if (!Agni::valid_color_value(opts.color_flag)) {
        return fail("--color takes auto, always or never");
      }
    } else if (arg.starts_with("--diagnostic-style=")) {
      opts.diagnostic_style_flag = arg.substr(19);
      if (!Agni::valid_diagnostic_style(opts.diagnostic_style_flag)) {
        return fail("--diagnostic-style takes auto, short, plain or rich");
      }
    } else if (arg.starts_with("--progress=")) {
      opts.progress_flag = arg.substr(11);
      if (!Agni::progress::valid_value(opts.progress_flag)) {
        return fail("--progress takes auto, always or never");
      }
    } else if (arg.starts_with("--priority=")) {
      opts.priority_flag = arg.substr(11);
      if (!Agni::ValidProcessPriority(opts.priority_flag)) {
        return fail("--priority takes below-normal, normal or high");
      }
    } else if (arg.starts_with('-')) {
      report.suggest_usage = true;
      return fail("unknown option: " + arg);
    } else {
      opts.positional.push_back(arg);
    }
  }
  if (opts.diagnostics &&
      (!report.json || (!check_or_lint && report.command != "build"))) {
    return fail(
        "--diagnostics-version needs check or build with --format json");
  }
  return opts;
}

std::expected<void, Project::Error> ProjectOptions::ValidateForCommand(
    const ProjectReportOptions& report) const {
  const bool check_or_lint =
      report.command == "check" || report.command == "lint";
  const bool is_upgrade_command = report.command == "upgrade";
  const bool bench_cmd = report.command == "bench";
  const bool fuzz = report.command == "fuzz";
  const bool executable_command =
      report.command == "build" || report.command == "run";
  const bool build_dir_command = executable_command ||
                                 report.command == "test" || bench_cmd ||
                                 fuzz || report.command == "clean";
  if ((library && report.command != "new") ||
      ((!path.empty() || git.has_url || git.has_rev || git.has_tag ||
        git.has_branch || git.has_subdir || git.has_package) &&
       report.command != "add") ||
      (git.has_version && report.command != "add" && !is_upgrade_command) ||
      ((upgrade.check || upgrade.force || upgrade.has_repo ||
        upgrade.has_api_url) &&
       !is_upgrade_command) ||
      (!build.output.empty() && !executable_command) ||
      (!build.timings.empty() && !executable_command &&
       report.command != "check") ||
      (!build.build_dir.empty() && !build_dir_command) ||
      (!build.copy_to.empty() && !executable_command) ||
      ((!build.deny_panic_from.empty() || !build.panic_allowlist.empty()) &&
       !executable_command && !check_or_lint) ||
      (!build.panic_allowlist.empty() && build.deny_panic_from.empty()) ||
      ((check.lint_check || check.doc_check || check.deny_warnings) &&
       !check_or_lint) ||
      (check.check_tests && !check_or_lint && report.command != "fix") ||
      (check.check_tests && fix.has_migrate) ||
      (!fix.codes.empty() && (report.command != "fix" || fix.has_migrate)) ||
      (check.check_conventions && report.command != "doc" && !check_or_lint) ||
      (dry_run && report.command != "fix" && report.command != "publish") ||
      (dry_run && fix.apply_flag) ||
      (!registry.selector.empty() && report.command != "login" &&
       report.command != "logout" && report.command != "publish" &&
       report.command != "yank" && report.command != "owner" &&
       report.command != "add") ||
      ((registry.has_login_device || registry.has_login_token) &&
       report.command != "login") ||
      (registry.allow_dirty && report.command != "publish") ||
      ((registry.yank_undo || !registry.yank_reason.empty()) &&
       report.command != "yank") ||
      ((!registry.owner_add_login.empty() ||
        !registry.owner_remove_login.empty() || registry.owner_list) &&
       report.command != "owner") ||
      ((fix.has_migrate || fix.apply_flag ||
        !fix.diagnostics_json_path.empty()) &&
       report.command != "fix") ||
      (!fix.diagnostics_json_path.empty() && !fix.has_migrate) ||
      (report.command == "clean" &&
       (report.locked || report.offline ||
        (!build.target.empty() && build.target != host_target().name) ||
        !build.error_limit.empty() || !build.borrow_scale.empty() ||
        !build.jobs.empty() || build.no_incremental ||
        build.verify_incremental || !build.cache_dir.empty())) ||
      (report.command == "fix" &&
       (build.no_incremental || build.verify_incremental ||
        !build.jobs.empty())) ||
      // RF2.d.6 (F-043): `agni check --release` / `--profile release` checks as
      // the release build does (agni check --release; the panic gate sees
      // release lowering).
      ((build.release && !check_or_lint && report.command != "fix" &&
        !executable_command && report.command != "test" && !bench_cmd &&
        !fuzz) ||
       ((!build.profile.empty() || !build.requested_features.empty() ||
         build.no_default_features || build.all_features) &&
        report.command == "clean") ||
       ((!build.debug.empty() || !build.sanitize.empty() ||
         !build.opt_level.empty() || !build.lto.empty() ||
         !build.backend.empty() || build.dev_shared_deps_flag.has_value()) &&
        !executable_command && report.command != "test" && !bench_cmd &&
        !fuzz)) ||
      ((bench.dev || !bench.save.empty() || !bench.ab.empty() ||
        bench.max_ratio) &&
       !bench_cmd) ||
      (bench.max_ratio && bench.ab.empty()) ||
      (passthrough && !fuzz && report.command != "run") ||
      ((!doc_out.empty() || open_site) && report.command != "doc") ||
      (!build.cache_dir.empty() && !executable_command && !check_or_lint &&
       report.command != "fix" && report.command != "test" && !bench_cmd &&
       !fuzz && report.command != "doc") ||
      ((!test.jobs.empty() || !test.excludes.empty() ||
        !test.include_tags.empty() || !test.exclude_tags.empty() ||
        test.fail_fast || test.separate_bins) &&
       report.command != "test") ||
      (build.explain_cache && !executable_command && report.command != "test" &&
       !bench_cmd && !fuzz)) {
    return std::unexpected(
        Project::Error("PKG0001",
                       "option does not apply to the requested command"));
  }
  if (report.offline &&
      (report.command == "login" || report.command == "yank" ||
       report.command == "owner" || is_upgrade_command ||
       (report.command == "publish" && !dry_run))) {
    return std::unexpected(Project::Error(
        "PKG0001",
        "--offline cannot be used with `" + report.command + "`" +
            (report.command == "publish" ? " (without --dry-run)" : "")));
  }
  return {};
}
}  // namespace Agni::cli
