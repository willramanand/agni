#include "cli/project_options.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include "cli/project_request.h"
#include "diagnostic_index.hpp"
#include "diagnostic_render.hpp"
#include "diagnostics/diagnostic.h"
#include "noop.hpp"
#include "package/error.h"
#include "package/panic_policy.h"
#include "platform/environment.h"
#include "platform/process_tuning.h"
#include "progress.hpp"
#include "support/count/ParseCount.hpp"
#include "target.hpp"

namespace crux::cli {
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

ProjectOptions::ProjectOptions(const ProjectRequest& invocation,
                               ProjectReportOptions& report)
    : manifest(std::filesystem::current_path()) {
  const auto argc = static_cast<int>(invocation.arguments.size());
  const auto* argv = invocation.arguments.data();
  const bool is_lint_command = report.command == "lint";
  const bool check_or_lint = report.command == "check" || is_lint_command;
  check.lint_check = is_lint_command;
  build.target = host_target().name;
  // Verification must also bypass the in-process no-op to detect stale hits.
  const auto verify_environment = AgniEnv("VERIFY_INCREMENTAL").value_or("");
  build.verify_incremental =
      !verify_environment.empty() && verify_environment != "0";
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--") {
      // Preserve each remaining argument verbatim for the program or libFuzzer.
      passthrough = true;
      program_arguments.assign(argv + i + 1, argv + argc);
      break;
    }
    auto value = [&]() -> std::string {
      if (i + 1 == argc) {
        report.suggest_usage = true;
        throw project::Error("PKG0001", "missing value after " + arg);
      }
      return argv[++i];
    };
    if (arg == "--format") {
      const auto format = value();
      if (format != "json" && format != "human") {
        throw project::Error("PKG0001", "supported formats are human and json");
      }
      report.json = format == "json";
    } else if (arg == "--diagnostics-version") {
      const auto requested = crux::diagnostic_version(value());
      if (!requested || diagnostics) {
        throw project::Error(
            "PKG0001", "specify --diagnostics-version once with 1.1 or 1.2");
      }
      diagnostics = requested;
    } else if (arg == "--json") {
      report.json = true;
    } else if (arg == "--dev") {
      bench.dev = true;
    } else if (arg == "--save") {
      bench.save = value();
    } else if (arg == "--ab") {
      bench.ab = value();
    } else if (arg == "--max-ratio") {
      const auto s_val = value();
      try {
        std::size_t pos = 0;
        const double r = std::stod(s_val, &pos);
        if (pos != s_val.size() || !(r > 0.0)) {
          throw project::Error("PKG0001",
                               "--max-ratio takes a positive number");
        }
        bench.max_ratio = r;
      } catch (const project::Error&) {
        throw;
      } catch (...) {
        throw project::Error("PKG0001", "--max-ratio takes a positive number");
      }
    } else if (arg == "--manifest-path") {
      manifest = value();
    } else if (arg == "--locked") {
      report.locked = true;
    } else if (arg == "--offline") {
      report.offline = true;
    } else if (arg == "--release") {
      build.release = true;
    } else if (arg == "--profile") {
      // H5.3a: dev, release or a root [profile.<name>] (resolved once the graph
      // loads).
      build.profile = value();
      if (!crux::valid_build_name(build.profile)) {
        throw project::Error("PKG0001", "--profile takes a profile name");
      }
      if (build.profile == "release") {
        build.release = true;
      }
    } else if (arg == "--features") {
      // H5.3a: comma-separated root package features (validated against
      // [features]).
      std::string list = value();
      for (std::size_t at = 0; at <= list.size();) {
        const auto comma = std::min(list.find(',', at), list.size());
        build.requested_features.push_back(list.substr(at, comma - at));
        if (!crux::valid_build_name(build.requested_features.back()) ||
            build.requested_features.size() > crux::max_build_features) {
          throw project::Error("PKG0001",
                               "--features takes comma-separated feature "
                               "names");
        }
        at = comma + 1;
      }
    } else if (arg == "--no-default-features") {
      build.no_default_features = true;
    } else if (arg == "--all-features") {
      build.all_features = true;
    } else if (arg == "--debug" || arg.starts_with("--debug=")) {
      // H1.3a: `--debug` = full; the flag wins over the manifest profile.
      build.debug = arg == "--debug" ? "full" : arg.substr(8);
      if (build.debug != "none" && build.debug != "lines" &&
          build.debug != "full") {
        throw project::Error("PKG0001", "--debug takes none, lines or full");
      }
    } else if (arg.starts_with("--opt-level=")) {
      build.opt_level = arg.substr(12);
      if (build.opt_level != "0" && build.opt_level != "1" &&
          build.opt_level != "2" && build.opt_level != "3") {
        throw project::Error("PKG0001", "--opt-level takes 0, 1, 2 or 3");
      }
    } else if (arg.starts_with("--lto=")) {
      build.lto = arg.substr(6);
      if (build.lto != "off" && build.lto != "full" && build.lto != "thin") {
        throw project::Error("PKG0001", "--lto takes off, full or thin");
      }
    } else if (arg.starts_with("--backend=")) {
      build.backend = arg.substr(10);
      if (build.backend != "auto" && build.backend != "fast" &&
          build.backend != "llvm") {
        throw project::Error("PKG0001", "--backend takes auto, fast or llvm");
      }
    } else if (arg.starts_with("--sanitize=")) {
      // H1.5 slice 5c (D515): a compiler sanitizer set name or `none` (off);
      // wins over the manifest profile. The compiler validates the selected
      // sets (E0816); value never echoed.
      const auto set = crux::sanitizer_set(std::string_view(arg).substr(11));
      if (!set && arg.substr(11) != "none") {
        throw project::Error(
            "PKG0001",
            "--sanitize takes " + crux::sanitizer_choices(true, false));
      }
      build.sanitize = set ? *set : std::string("none");
    } else if (arg == "--vendor" && report.command == "bind-c" && i == 2) {
      vendor = true;
    } else if (arg.starts_with("--deny-panic-from=")) {
      for (std::size_t at = 18; at <= arg.size();) {
        const auto comma = std::min(arg.find(',', at), arg.size());
        auto symbol = arg.substr(at, comma - at);
        at = comma + 1;
        if (!project::ValidCSymbol(symbol) ||
            build.deny_panic_from.size() >= project::kMaxPanicEntries) {
          throw project::Error("PKG0001",
                               "--deny-panic-from takes at most " +
                                   std::to_string(project::kMaxPanicEntries) +
                                   " comma-separated `export C fn` symbols");
        }
        if (std::find(build.deny_panic_from.begin(),
                      build.deny_panic_from.end(),
                      symbol) == build.deny_panic_from.end()) {
          build.deny_panic_from.push_back(std::move(symbol));
        }
      }
    } else if (arg.starts_with("--panic-allowlist=")) {
      if (arg.size() == 18) {
        throw project::Error("PKG0001", "--panic-allowlist takes a file");
      }
      build.panic_allowlist = std::filesystem::absolute(arg.substr(18));
    } else if (arg == "--lib") {
      library = true;
    } else if (arg == "--target") {
      build.target = value();
    } else if (arg == "--error-limit") {
      build.error_limit = value();
      if (!crux::parse_count(build.error_limit)) {
        throw project::Error(
            "PKG0001", "--error-limit takes a decimal count (0 = unlimited)");
      }
    } else if (arg == "--no-incremental") {
      build.no_incremental = true;
    } else if (arg == "--explain-cache") {
      build.explain_cache = true;
    } else if (arg == "--fail-fast") {
      test.fail_fast = true;
    } else if (arg == "--separate-test-bins") {
      test.separate_bins = true;
    } else if (arg == "--daemon") {
      build.daemon_flag = true;
    } else if (arg == "--no-daemon") {
      build.daemon_flag = false;
    } else if (arg == "--dev-shared-deps") {
      build.dev_shared_deps_flag = true;
    } else if (arg == "--no-dev-shared-deps") {
      build.dev_shared_deps_flag = false;
    } else if (arg == "--verify-incremental") {
      build.verify_incremental = true;
    } else if (arg == "--borrow-work-scale") {
      build.borrow_scale = value();
      if (!crux::parse_count(build.borrow_scale)) {
        throw project::Error(
            "PKG0001",
            "--borrow-work-scale takes a decimal multiplier (0 = unlimited)");
      }
    } else if (arg == "-j") {
      build.jobs = value();
      const auto count = crux::parse_count(build.jobs);
      if (!count || *count == 0) {
        throw project::Error("PKG0001",
                             "-j takes a positive decimal thread count");
      }
    } else if (arg == "--test-jobs" || arg.starts_with("--test-jobs=")) {
      test.jobs = arg == "--test-jobs" ? value() : arg.substr(12);
      const auto count = crux::parse_count(test.jobs);
      if (!count || *count == 0) {
        throw project::Error(
            "PKG0001", "--test-jobs takes a positive decimal thread count");
      }
    } else if (arg == "--exclude" || arg.starts_with("--exclude=")) {
      const auto excluded = arg == "--exclude" ? value() : arg.substr(10);
      if (excluded.empty()) {
        throw project::Error("PKG0001", "--exclude takes a non-empty filter");
      }
      test.excludes.push_back(excluded);
    } else if (arg == "--tag" || arg.starts_with("--tag=") ||
               arg == "--exclude-tag" || arg.starts_with("--exclude-tag=")) {
      const bool excluding =
          arg == "--exclude-tag" || arg.starts_with("--exclude-tag=");
      const auto eq = arg.find('=');
      const std::string raw =
          eq == std::string::npos ? value() : arg.substr(eq + 1);
      if (!excluding && report.command == "add") {
        git.tag = raw;
        git.has_tag = true;
        continue;
      }
      if (raw.empty()) {
        throw project::Error(
            "PKG0001", std::string(excluding ? "--exclude-tag" : "--tag") +
                           " takes comma-separated tag names");
      }
      auto& dest = excluding ? test.exclude_tags : test.include_tags;
      for (std::size_t at = 0; at <= raw.size();) {
        const auto comma = std::min(raw.find(',', at), raw.size());
        const auto tag = raw.substr(at, comma - at);
        if (!ValidTestTag(tag)) {
          throw project::Error(
              "PKG0001", std::string(excluding ? "--exclude-tag" : "--tag") +
                             " takes comma-separated tags (1-64 ASCII a-z, "
                             "A-Z, 0-9, _, ., -)");
        }
        dest.push_back(tag);
        at = comma + 1;
      }
    } else if (arg == "-o") {
      build.output = value();
    } else if (arg == "--cache-dir") {
      build.cache_dir = value();
      if (build.cache_dir.empty()) {
        throw project::Error("PKG0001", "--cache-dir takes a directory");
      }
    } else if (arg == "--build-dir" || arg.starts_with("--build-dir=")) {
      build.build_dir = arg == "--build-dir" ? value() : arg.substr(12);
      if (build.build_dir.empty()) {
        throw project::Error("PKG0001", "--build-dir takes a directory");
      }
    } else if (arg == "--copy-to" || arg.starts_with("--copy-to=")) {
      build.copy_to = arg == "--copy-to" ? value() : arg.substr(10);
      if (build.copy_to.empty()) {
        throw project::Error("PKG0001", "--copy-to takes a directory");
      }
    } else if (arg == "--timings") {
      build.timings = value();
    } else if (arg == "--path") {
      path = value();
    } else if (arg == "--git" || arg.starts_with("--git=")) {
      git.url = arg == "--git" ? value() : arg.substr(6);
      git.has_url = true;
    } else if (arg == "--rev" || arg.starts_with("--rev=")) {
      git.rev = arg == "--rev" ? value() : arg.substr(6);
      git.has_rev = true;
    } else if (arg == "--branch" || arg.starts_with("--branch=")) {
      git.branch = arg == "--branch" ? value() : arg.substr(9);
      git.has_branch = true;
    } else if (arg == "--version" || arg.starts_with("--version=")) {
      git.version = arg == "--version" ? value() : arg.substr(10);
      git.has_version = true;
    } else if (arg == "--subdir" || arg.starts_with("--subdir=")) {
      git.subdir = arg == "--subdir" ? value() : arg.substr(9);
      git.has_subdir = true;
    } else if (arg == "--package" || arg.starts_with("--package=")) {
      git.package = arg == "--package" ? value() : arg.substr(10);
      git.has_package = true;
    } else if (arg == "--out") {
      doc_out = value();
    } else if (arg == "--open") {
      open_site = true;
    } else if (arg == "--policy" && is_lint_command) {
      check.inspect_policy = true;
    } else if (arg == "--lint") {
      check.lint_check = true;
    } else if (arg == "--deny-warnings") {
      check.deny_warnings = true;
    } else if (arg == "--doc-check") {
      check.doc_check = true;
    } else if (arg == "--check-conventions") {
      check.check_conventions = true;
    } else if (arg == "--test") {
      check.check_tests = true;
    } else if (arg == "--dry-run") {
      dry_run = true;
    } else if (arg == "--allow-dirty") {
      registry.allow_dirty = true;
    } else if (arg == "--registry" || arg.starts_with("--registry=")) {
      registry.selector = arg == "--registry" ? value() : arg.substr(11);
      if (registry.selector.empty()) {
        throw project::Error("PKG0001",
                             "--registry takes a registry URL or name");
      }
    } else if (arg == "--device") {
      registry.has_login_device = true;
    } else if (arg == "--token" || arg.starts_with("--token=")) {
      registry.has_login_token = true;
      if (arg.starts_with("--token=")) {
        registry.login_token = arg.substr(8);
      } else if (i + 1 < argc &&
                 !std::string_view(argv[i + 1]).starts_with('-')) {
        registry.login_token = argv[++i];
      }
    } else if (arg == "--undo") {
      registry.yank_undo = true;
    } else if (arg == "--reason" || arg.starts_with("--reason=")) {
      registry.yank_reason = arg == "--reason" ? value() : arg.substr(9);
    } else if (arg == "--add" || arg.starts_with("--add=")) {
      registry.owner_add_login = arg == "--add" ? value() : arg.substr(6);
    } else if (arg == "--remove" || arg.starts_with("--remove=")) {
      registry.owner_remove_login = arg == "--remove" ? value() : arg.substr(9);
    } else if (arg == "--list") {
      registry.owner_list = true;
    } else if (arg == "--check") {
      upgrade.check = true;
    } else if (arg == "--force") {
      upgrade.force = true;
    } else if (arg == "--repo" || arg.starts_with("--repo=")) {
      upgrade.repo = arg == "--repo" ? value() : arg.substr(7);
      upgrade.has_repo = true;
    } else if (arg == "--api-url" || arg.starts_with("--api-url=")) {
      upgrade.api_url = arg == "--api-url" ? value() : arg.substr(10);
      upgrade.has_api_url = true;
    } else if (arg == "--apply" || arg == "--no-dry-run") {
      fix.apply_flag = true;
    } else if (arg == "--migrate" || arg.starts_with("--migrate=")) {
      fix.has_migrate = true;
      fix.migrate_target = arg == "--migrate" ? value() : arg.substr(10);
    } else if (arg == "--code" || arg.starts_with("--code=")) {
      const std::string raw = arg == "--code" ? value() : arg.substr(7);
      if (raw.empty()) {
        throw project::Error("PKG0001",
                             "--code takes one or more diagnostic codes");
      }
      std::size_t pos = 0;
      while (true) {
        const std::size_t comma = raw.find(',', pos);
        const std::string_view part =
            comma == std::string::npos
                ? std::string_view(raw).substr(pos)
                : std::string_view(raw).substr(pos, comma - pos);
        if (part.empty()) {
          throw project::Error("PKG0001", "empty diagnostic code in --code");
        }
        const auto explained = crux::explain_diagnostic(part);
        if (!explained) {
          throw project::Error(
              "PKG0001",
              "unknown diagnostic code '" + std::string(part) + "' in --code");
        }
        fix.codes.insert(std::string(explained->code));
        if (comma == std::string::npos) {
          break;
        }
        pos = comma + 1;
      }
    } else if (arg == "--diagnostics-json" ||
               arg.starts_with("--diagnostics-json=")) {
      fix.diagnostics_json_path =
          arg == "--diagnostics-json" ? value() : arg.substr(19);
    } else if (arg == "-q" || arg == "--quiet") {
      quiet = true;
    } else if (arg == "-v" || arg == "--verbose") {
      verbose = true;
    } else if (arg.starts_with("--color=")) {
      color_flag = arg.substr(8);
      if (!crux::valid_color_value(color_flag)) {
        throw project::Error("PKG0001", "--color takes auto, always or never");
      }
    } else if (arg.starts_with("--diagnostic-style=")) {
      diagnostic_style_flag = arg.substr(19);
      if (!crux::valid_diagnostic_style(diagnostic_style_flag)) {
        throw project::Error(
            "PKG0001", "--diagnostic-style takes auto, short, plain or rich");
      }
    } else if (arg.starts_with("--progress=")) {
      progress_flag = arg.substr(11);
      if (!crux::progress::valid_value(progress_flag)) {
        throw project::Error("PKG0001",
                             "--progress takes auto, always or never");
      }
    } else if (arg.starts_with("--priority=")) {
      priority_flag = arg.substr(11);
      if (!crux::ValidProcessPriority(priority_flag)) {
        throw project::Error("PKG0001",
                             "--priority takes below-normal, normal or high");
      }
    } else if (arg.starts_with('-')) {
      report.suggest_usage = true;
      throw project::Error("PKG0001", "unknown option: " + arg);
    } else {
      positional.push_back(arg);
    }
  }
  if (diagnostics &&
      (!report.json || (!check_or_lint && report.command != "build"))) {
    throw project::Error(
        "PKG0001",
        "--diagnostics-version needs check or build with --format json");
  }
}

void ProjectOptions::ValidateForCommand(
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
    throw project::Error("PKG0001",
                         "option does not apply to the requested command");
  }
  if (report.offline &&
      (report.command == "login" || report.command == "yank" ||
       report.command == "owner" || is_upgrade_command ||
       (report.command == "publish" && !dry_run))) {
    throw project::Error(
        "PKG0001",
        "--offline cannot be used with `" + report.command + "`" +
            (report.command == "publish" ? " (without --dry-run)" : ""));
  }
}
}  // namespace crux::cli
