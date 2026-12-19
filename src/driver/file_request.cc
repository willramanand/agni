#include "driver/file_request.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "codegen/pool.hpp"
#include "crux.hpp"
#include "diagnostic_render.hpp"
#include "diagnostics/diagnostic.h"
#include "driver/file_export.h"
#include "noop.hpp"
#include "platform/process_tuning.h"
#include "progress.hpp"
#include "source/source_file.h"
#include "target.hpp"

namespace crux {
namespace fs = std::filesystem;

FileRequest::FileRequest(int argc, char* const* argv,
                         const FileExporter& exporter)
    : command(argc > 1 ? argv[1] : "help"),
      target(host_target().name),
      file_export{exporter, {}, {}},
      no_incremental(incremental_disabled_by_environment()),
      backend(backend_from_environment()) {}

void FileRequest::ReadDiagnosticPreferences(int argc, char* const* argv) {
  // Detect JSON/color/style preferences even if an earlier argument is invalid.
  for (int i = 2; i < argc; ++i) {
    const std::string_view opt(argv[i]);
    if ((opt == "--format" && i + 1 < argc &&
         std::string_view(argv[i + 1]) == "json") ||
        (command == "capabilities" && opt == "--json")) {
      json = true;
    } else if (opt == "--diagnostics-version" && i + 1 < argc) {
      version =
          diagnostic_version(argv[i + 1]).value_or(DiagnosticVersion::v11);
    } else if (opt.starts_with("--color=") &&
               valid_color_value(opt.substr(8))) {
      color_flag = std::string(opt.substr(8));
    } else if (opt.starts_with("--diagnostic-style=") &&
               valid_diagnostic_style(opt.substr(19))) {
      diagnostic_style_flag = std::string(opt.substr(19));
    }
  }
  set_diagnostic_color(resolve_color(color_flag, json));
  set_diagnostic_style(
      resolve_diagnostic_style(diagnostic_style_flag, color_flag, json));
}

void FileRequest::ParseOptions(int argc, char* const* argv, Source& source) {
  ReadDiagnosticPreferences(argc, argv);
  bool version_seen = false;
  static const std::set<std::string> kKnownCommands = {
      "help",  "--help", "-h",  "--version", "capabilities",
      "check", "build",  "run", "doc"};
  if (!kKnownCommands.contains(command)) {
    source.fail(
        "E0901",
        "command '" + command + "' is not implemented; use capabilities",
        {0, 0});
  }
  for (int i = 2; i < argc; ++i) {
    std::string arg = argv[i];
    auto value = [&]() -> std::string {
      if (i + 1 >= argc) {
        source.fail("E0005", "missing value after " + arg, {0, 0});
      }
      return argv[++i];
    };
    if (command == "capabilities" && arg == "--json") {
      json = true;
      continue;
    }
    if (command == "capabilities" && arg.starts_with('-') &&
        arg != "--format" && arg != "--target" && arg != "--daemon" &&
        arg != "--no-daemon" && !arg.starts_with("--color=") &&
        !arg.starts_with("--diagnostic-style=")) {
      source.fail("E0005", "unknown capabilities option '" + arg + "'", {0, 0});
    }
    if (arg == "--format") {
      auto f = value();
      if (command == "capabilities" && f != "json" && f != "human") {
        source.fail("E0005", "capabilities format must be json or human",
                    {0, 0});
      }
      if (f != "json" && f != "human" && f != "html") {
        source.fail("E0005", "format must be json, human or html", {0, 0});
      }
      json = f == "json";
      html_format = f == "html";
      human_format = f == "human";
    } else if (arg == "--diagnostics-version") {
      const auto requested = diagnostic_version(value());
      if (!requested || version_seen) {
        source.fail("E0005",
                    "specify --diagnostics-version once with 1.1 or 1.2",
                    {0, 0});
      }
      version_seen = true;
      version = *requested;
    } else if (arg == "--out") {
      doc_out = value();
    } else if (arg == "--release") {
      release = true;
    } else if (arg == "--doc-check") {
      doc_check = true;
    } else if (arg == "--check-conventions") {
      check_conventions = true;
    } else if (arg == "--strict-build") {
      strict_build = lint_check = true;
    } else if (arg == "--lint") {
      lint_check = true;
    } else if (arg == "--deny-warnings") {
      deny_warnings = true;
    } else if (arg == "--trace-resources") {
      trace_resources = true;
    } else if (arg == "--error-traces") {
      error_traces = true;
    } else if (arg == "--emit-llvm") {
      emit_llvm = true;
    } else if (arg == "--emit-obj") {
      emit_obj = true;
    } else if (arg.starts_with("--debug=")) {
      // H1.1 internal flag (D294): not in help until H1.3 adds the manifest
      // setting.
      const auto level = arg.substr(8);
      if (level == "none") {
        debug_level = LoweringOptions::Debug::None;
      } else if (level == "lines") {
        debug_level = LoweringOptions::Debug::Lines;
      } else if (level == "full") {
        debug_level = LoweringOptions::Debug::Full;
      } else {
        source.fail("E0005", "--debug must be none, lines or full", {0, 0});
      }
    } else if (arg.starts_with("--sanitize=")) {
      // H1.5 (D508): the set names; which ones build is checked per target
      // below.
      const auto set = sanitizer_set(std::string_view(arg).substr(11));
      if (!set) {
        source.fail("E0005",
                    "--sanitize must be " + sanitizer_choices(false, false),
                    {0, 0});
      }
      sanitize = *set;
    } else if (arg.starts_with("--link-lib=")) {
      // R6a.8 (D988): a bare system library name (never a flag or path);
      // repeats collapse, at most max_link_libraries.
      const auto library = arg.substr(11);
      if (!valid_link_library(library)) {
        source.fail(
            "E0005",
            "--link-lib takes a bare library name: ASCII letters, digits, '_', "
            "'.', '+' or '-', not starting with '-' or '.'",
            {0, 0});
      }
      if (std::find(link_libraries.begin(), link_libraries.end(), library) ==
          link_libraries.end()) {
        link_libraries.push_back(library);
      }
      if (link_libraries.size() > max_link_libraries) {
        source.fail(
            "E0005",
            "at most " + std::to_string(max_link_libraries) + " --link-lib",
            {0, 0});
      }
    } else if (arg.starts_with("--link-archive=")) {
      const auto archive = arg.substr(15);
      // CI.2: an absolute path only (the driver passes canonical ones), so the
      // linker does not read it as an option (`-x`) or a response file (`@x`).
      // Windows accepts `//server/share`, but lld-link can read a leading
      // slash as an option. The Windows driver passes `\\server\share`.
      // Cross-host COFF linking relies on lld-link's POSIX path fallback.
      bool option_like = false;
#ifdef _WIN32
      option_like = archive.starts_with('/');
#endif
      if (archive.empty() || option_like || !fs::path(archive).is_absolute()) {
        source.fail("E0005", "--link-archive requires an absolute file path",
                    {0, 0});
      }
      if (std::find(link_archives.begin(), link_archives.end(), archive) ==
          link_archives.end()) {
        link_archives.push_back(archive);
      }
      if (link_archives.size() > max_link_archives) {
        source.fail("E0005",
                    "at most " + std::to_string(max_link_archives) +
                        " --link-archive entries",
                    {0, 0});
      }
    } else if (arg == "--link-cpp") {
      link_cpp = true;
    } else if (arg.starts_with("--cpu=")) {
      cpu = arg.substr(6);
    } else if (arg.starts_with("--target-feature=")) {
      for (size_t at = 17; at <= arg.size();) {
        const auto comma = std::min(arg.find(',', at), arg.size());
        target_feature_changes.push_back(arg.substr(at, comma - at));
        at = comma + 1;
        if (target_feature_changes.size() > max_target_feature_changes) {
          break;  // reported by target_config_error
        }
      }
    } else if (arg.starts_with("--profile=")) {
      profile = arg.substr(10);
      if (!valid_build_name(profile)) {
        source.fail(
            "E0005",
            "--profile takes a name of 1 to 64 lowercase ASCII letters, "
            "digits, '_' or '-'",
            {0, 0});
      }
    } else if (arg.starts_with("--feature=") ||
               arg.starts_with("--declare-feature=")) {
      const bool enable = arg.starts_with("--feature=");
      auto& list = enable ? features : declared_features;
      auto feature = arg.substr(enable ? 10 : 18);
      if (!valid_build_name(feature)) {
        source.fail(
            "E0005",
            "--feature takes a name of 1 to 64 lowercase ASCII letters, "
            "digits, '_' or '-'",
            {0, 0});
      }
      if (std::find(list.begin(), list.end(), feature) == list.end()) {
        list.push_back(std::move(feature));
      }
      if (list.size() > max_build_features) {
        source.fail(
            "E0005",
            "at most " + std::to_string(max_build_features) + " --feature",
            {0, 0});
      }
    } else if (arg.starts_with("--opt-level=")) {
      const auto level = arg.substr(12);
      if (level != "0" && level != "1" && level != "2" && level != "3") {
        source.fail("E0005", "--opt-level must be 0, 1, 2 or 3", {0, 0});
      }
      opt_level = level[0] - '0';
    } else if (arg.starts_with("--lto=")) {
      lto = arg.substr(6);
      if (lto != "off" && lto != "full" && lto != "thin") {
        source.fail("E0005", "--lto must be off or full", {0, 0});
      }
    } else if (arg.starts_with("--backend=")) {
      backend = arg.substr(10);
      backend_flag_set = true;
      if (backend != "auto" && backend != "fast" && backend != "llvm") {
        source.fail("E0005", "--backend must be auto, fast or llvm", {0, 0});
      }
    } else if (arg.starts_with("--unsafe-checks=")) {
      const auto setting = arg.substr(16);
      if (setting != "on" && setting != "off") {
        source.fail("E0005", "--unsafe-checks must be on or off", {0, 0});
      }
      unsafe_checks_flag = setting == "on";
    } else if (arg.starts_with("--deny-panic-from=")) {
      auto& entries = panic_gate.entries;
      for (size_t at = 18; at <= arg.size();) {
        const auto comma = std::min(arg.find(',', at), arg.size());
        auto entry = arg.substr(at, comma - at);
        at = comma + 1;
        if (entry.empty()) {
          source.fail("E0005", "--deny-panic-from takes `export C fn` symbols",
                      {0, 0});
        }
        if (std::find(entries.begin(), entries.end(), entry) == entries.end()) {
          entries.push_back(std::move(entry));
        }
      }
    } else if (arg.starts_with("--panic-allowlist=")) {
      panic_gate.allowlist_path = arg.substr(18);
      if (panic_gate.allowlist_path.empty()) {
        source.fail("E0005", "--panic-allowlist takes a file", {0, 0});
      }
    } else if (arg.starts_with("--fuzz-target=")) {
      fuzz_target = arg.substr(14);
      if (fuzz_target.empty()) {
        source.fail("E0005", "--fuzz-target takes a function name", {0, 0});
      }
    } else if (arg.starts_with("--remap-path-prefix=")) {
      const auto pair = arg.substr(20);
      const auto split = pair.find('=');
      if (split == std::string::npos || split == 0) {
        source.fail("E0005", "--remap-path-prefix takes FROM=TO", {0, 0});
      }
      remap.emplace_back(pair.substr(0, split), pair.substr(split + 1));
    } else if (arg == "--lib") {
      library_kind = value();
      if (library_kind != "shared" && library_kind != "static" &&
          library_kind != "reloadable") {
        source.fail("E0005", "--lib takes shared, static, or reloadable",
                    {0, 0});
      }
    } else if (arg == "--emit-header") {
      header_path = fs::absolute(value()).lexically_normal();
    } else if (arg == "--test") {
      test_build = true;
    } else if (arg == "--bench") {
      bench_build = true;
    } else if (arg == "--no-incremental") {
      no_incremental = true;
    } else if (arg == "--verify-incremental") {
      // main() takes it off a build's arguments (verify_incremental.hpp).
      source.fail("E0005", "--verify-incremental works with build only",
                  {0, 0});
    } else if (arg == "--test-modules") {
      test_modules_path = value();
    } else if (arg == "-o" || arg == "--output") {
      output = value();
    } else if (arg == "--timings") {
      timings_path = value();
    } else if (arg == "--emit-deps") {
      emit_deps_path = value();
    } else if (arg.starts_with("--emit-deps=")) {
      emit_deps_path = arg.substr(12);
      if (emit_deps_path.empty()) {
        source.fail("E0005", "missing value after --emit-deps=", {0, 0});
      }
    } else if (auto* path = file_export.Destination(arg)) {
      if (!path->empty()) {
        source.fail("E0005", arg + " requires exactly one path", {0, 0});
      }
      *path = value();
      if (path->empty()) {
        source.fail("E0005", arg + " requires exactly one path", {0, 0});
      }
    } else if (arg == "--emit-layout") {
      layout_path = value();  // H3.1b3 (D703): layout oracle input (D-C54)
    } else if (arg == "--module-root") {
      module_root = value();
    } else if (arg == "--std-root") {
      std_root = value();
    } else if (arg == "--source-plan") {
      source_plan_path = value();
    } else if (arg == "--cache-root") {
      cache_root = value();
    } else if (arg == "--target") {
      target = value();
    } else if (arg == "--error-limit") {
      const auto limit = parse_count(value());
      if (!limit) {
        source.fail("E0005",
                    "--error-limit takes a decimal count (0 = unlimited)",
                    {0, 0});
      }
      set_error_limit(*limit);
    } else if (arg == "--borrow-work-scale") {
      const auto scale = parse_count(value());
      if (!scale) {
        source.fail(
            "E0005",
            "--borrow-work-scale takes a decimal multiplier (0 = unlimited)",
            {0, 0});
      }
      set_borrow_work_scale(*scale);
    } else if (arg == "-j") {
      const auto count = parse_count(value());
      if (!count || *count == 0) {
        source.fail("E0005", "-j takes a positive decimal thread count",
                    {0, 0});
      }
      jobs = *count;
      set_frontend_jobs(jobs);  // P2 b3: the loader's prefetch too
    } else if (arg.starts_with("--progress=")) {
      progress_flag = arg.substr(11);
      if (!progress::valid_value(progress_flag)) {
        source.fail("E0005", "--progress takes auto, always or never", {0, 0});
      }
    } else if (arg.starts_with("--color=")) {
      color_flag = arg.substr(8);
      if (!valid_color_value(color_flag)) {
        source.fail("E0005", "--color takes auto, always or never", {0, 0});
      }
    } else if (arg.starts_with("--diagnostic-style=")) {
      diagnostic_style_flag = arg.substr(19);
      if (!valid_diagnostic_style(diagnostic_style_flag)) {
        source.fail("E0005",
                    "--diagnostic-style takes auto, short, plain or rich",
                    {0, 0});
      }
    } else if (arg.starts_with("--priority=")) {
      priority_flag = arg.substr(11);
      if (!ValidProcessPriority(priority_flag)) {
        source.fail("E0005", "--priority takes below-normal, normal or high",
                    {0, 0});
      }
    } else if (arg == "-v" || arg == "--verbose") {
      verbose = true;
    } else if (arg == "--explain-cache") {
      explain_cache = true;
    } else if (arg == "--daemon" || arg == "--no-daemon") {
      // Handled in main() before run_compiler; accepted here for
      // fallback/bypass paths.
    } else if (arg == "--dev-shared-deps") {
      dev_shared_deps_flag = true;
    } else if (arg == "--no-dev-shared-deps") {
      dev_shared_deps_flag = false;
    } else if (arg.starts_with('-')) {
      source.fail("E0005", "unknown option '" + arg + "'", {0, 0});
    } else if (input.empty()) {
      input = arg;
    } else {
      source.fail("E0005", "only one source input is supported", {0, 0});
    }
  }
  if (file_export.Validate(source, command == "check" && !module_root.empty() &&
                                       source_plan_path.empty() &&
                                       test_modules_path.empty())) {
    // An export must validate the selector and reproduce every artifact on each
    // check.
    no_incremental = true;
  }
  if (version_seen && (!json || (command != "check" && command != "build"))) {
    source.fail("E0005",
                "--diagnostics-version needs check or build with --format json",
                {0, 0});
  }
}
}  // namespace crux
