#include "driver/FileRequest.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <string_view>
#include <utility>

#include "base/concurrency/WorkerLimits.hpp"
#include "diagnostic_render.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileExport.hpp"
#include "lowering/api/Options.hpp"
#include "noop.hpp"
#include "platform/ProcessTuning.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "support/count/ParseCount.hpp"
#include "support/ToolName.hpp"
#include "target.hpp"

namespace Agni {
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
          ParseDiagnosticVersion(argv[i + 1]).value_or(DiagnosticVersion::V11);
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

namespace {
bool RecordRequestFailure(Source& source, std::string code,
                          std::string message) {
  RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0},
                                   source.Locate({0, 0})});
  return false;
}
}  // namespace

// The option owns its spelling. Only Value advances the cursor to a second
// token. A handler returning false must leave both cursor and request intact.
struct FileRequest::Argument {
  std::string spelling;
  int& index;
  int count;
  char* const* args;

  std::optional<std::string> Value(Source& source) const {
    if (index + 1 >= count) {
      RecordRequestFailure(source, "E0005", "missing value after " + spelling);
      return std::nullopt;
    }
    return std::string(args[++index]);
  }
};

bool FileRequest::ParseReportOption(const Argument& option, Source& source,
                                    bool& version_seen) {
  const auto& arg = option.spelling;
  if (arg == "--format") {
    auto f_opt = option.Value(source);
    if (!f_opt) {
      return false;
    }
    const auto& f = *f_opt;
    if (command == "capabilities" && f != "json" && f != "human") {
      return RecordRequestFailure(source, "E0005",
                                  "capabilities format must be json or human");
    }
    if (f != "json" && f != "human" && f != "html") {
      return RecordRequestFailure(source, "E0005",
                                  "format must be json, human or html");
    }
    json = f == "json";
    html_format = f == "html";
    human_format = f == "human";
  } else if (arg == "--diagnostics-version") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    const auto requested = ParseDiagnosticVersion(*value);
    if (!requested || version_seen) {
      return RecordRequestFailure(
          source, "E0005",
          "specify --diagnostics-version once with 1.1 or 1.2");
    }
    version_seen = true;
    version = *requested;
  } else if (arg == "--out") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    doc_out = *value;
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
  } else {
    return false;
  }
  return true;
}

bool FileRequest::ParseInstrumentationOption(const std::string& arg,
                                             Source& source) {
  if (arg.starts_with("--debug=")) {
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
      return RecordRequestFailure(source, "E0005",
                                  "--debug must be none, lines or full");
    }
  } else if (arg.starts_with("--sanitize=")) {
    // H1.5 (D508): the set names; which ones build is checked per target
    // below.
    const auto set = sanitizer_set(std::string_view(arg).substr(11));
    if (!set) {
      return RecordRequestFailure(
          source, "E0005",
          "--sanitize must be " + sanitizer_choices(false, false));
    }
    sanitize = *set;
  } else {
    return false;
  }
  return true;
}

bool FileRequest::ParseLinkOption(const std::string& arg, Source& source) {
  if (arg.starts_with("--link-lib=")) {
    // R6a.8 (D988): a bare system library name (never a flag or path);
    // repeats collapse, at most max_link_libraries.
    const auto library = arg.substr(11);
    if (!valid_link_library(library)) {
      return RecordRequestFailure(
          source, "E0005",
          "--link-lib takes a bare library name: ASCII letters, digits, '_', "
          "'.', '+' or '-', not starting with '-' or '.'");
    }
    if (std::find(link_libraries.begin(), link_libraries.end(), library) ==
        link_libraries.end()) {
      link_libraries.push_back(library);
    }
    if (link_libraries.size() > max_link_libraries) {
      return RecordRequestFailure(
          source, "E0005",
          "at most " + std::to_string(max_link_libraries) + " --link-lib");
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
      return RecordRequestFailure(
          source, "E0005", "--link-archive requires an absolute file path");
    }
    if (std::find(link_archives.begin(), link_archives.end(), archive) ==
        link_archives.end()) {
      link_archives.push_back(archive);
    }
    if (link_archives.size() > max_link_archives) {
      return RecordRequestFailure(
          source, "E0005",
          "at most " + std::to_string(max_link_archives) +
              " --link-archive entries");
    }
  } else if (arg == "--link-cpp") {
    link_cpp = true;
  } else {
    return false;
  }
  return true;
}

bool FileRequest::ParseTargetOption(const std::string& arg, Source& source) {
  if (arg.starts_with("--cpu=")) {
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
      return RecordRequestFailure(
          source, "E0005",
          "--profile takes a name of 1 to 64 lowercase ASCII letters, "
          "digits, '_' or '-'");
    }
  } else if (arg.starts_with("--feature=") ||
             arg.starts_with("--declare-feature=")) {
    const bool enable = arg.starts_with("--feature=");
    auto& list = enable ? features : declared_features;
    auto feature = arg.substr(enable ? 10 : 18);
    if (!valid_build_name(feature)) {
      return RecordRequestFailure(
          source, "E0005",
          "--feature takes a name of 1 to 64 lowercase ASCII letters, "
          "digits, '_' or '-'");
    }
    if (std::find(list.begin(), list.end(), feature) == list.end()) {
      list.push_back(std::move(feature));
    }
    if (list.size() > max_build_features) {
      return RecordRequestFailure(
          source, "E0005",
          "at most " + std::to_string(max_build_features) + " --feature");
    }
  } else {
    return false;
  }
  return true;
}

bool FileRequest::ParseBackendOption(const std::string& arg, Source& source) {
  if (arg.starts_with("--opt-level=")) {
    const auto level = arg.substr(12);
    if (level != "0" && level != "1" && level != "2" && level != "3") {
      return RecordRequestFailure(source, "E0005",
                                  "--opt-level must be 0, 1, 2 or 3");
    }
    opt_level = level[0] - '0';
  } else if (arg.starts_with("--lto=")) {
    lto = arg.substr(6);
    if (lto != "off" && lto != "full" && lto != "thin") {
      return RecordRequestFailure(source, "E0005",
                                  "--lto must be off or full");
    }
  } else if (arg.starts_with("--backend=")) {
    backend = arg.substr(10);
    backend_flag_set = true;
    if (backend != "auto" && backend != "fast" && backend != "llvm") {
      return RecordRequestFailure(source, "E0005",
                                  "--backend must be auto, fast or llvm");
    }
  } else if (arg.starts_with("--unsafe-checks=")) {
    const auto setting = arg.substr(16);
    if (setting != "on" && setting != "off") {
      return RecordRequestFailure(source, "E0005",
                                  "--unsafe-checks must be on or off");
    }
    unsafe_checks_flag = setting == "on";
  } else if (arg.starts_with("--deny-panic-from=")) {
    auto& entries = panic_gate.entries;
    for (size_t at = 18; at <= arg.size();) {
      const auto comma = std::min(arg.find(',', at), arg.size());
      auto entry = arg.substr(at, comma - at);
      at = comma + 1;
      if (entry.empty()) {
        return RecordRequestFailure(
            source, "E0005", "--deny-panic-from takes `export C fn` symbols");
      }
      if (std::find(entries.begin(), entries.end(), entry) == entries.end()) {
        entries.push_back(std::move(entry));
      }
    }
  } else if (arg.starts_with("--panic-allowlist=")) {
    panic_gate.allowlist_path = arg.substr(18);
    if (panic_gate.allowlist_path.empty()) {
      return RecordRequestFailure(source, "E0005",
                                  "--panic-allowlist takes a file");
    }
  } else if (arg.starts_with("--fuzz-target=")) {
    fuzz_target = arg.substr(14);
    if (fuzz_target.empty()) {
      return RecordRequestFailure(source, "E0005",
                                  "--fuzz-target takes a function name");
    }
  } else if (arg.starts_with("--remap-path-prefix=")) {
    const auto pair = arg.substr(20);
    const auto split = pair.find('=');
    if (split == std::string::npos || split == 0) {
      return RecordRequestFailure(source, "E0005",
                                  "--remap-path-prefix takes FROM=TO");
    }
    remap.emplace_back(pair.substr(0, split), pair.substr(split + 1));
  } else {
    return false;
  }
  return true;
}

bool FileRequest::ParseOutputOption(const Argument& option, Source& source) {
  const auto& arg = option.spelling;
  if (arg == "--lib") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    library_kind = *value;
    if (library_kind != "shared" && library_kind != "static" &&
        library_kind != "reloadable") {
      return RecordRequestFailure(
          source, "E0005", "--lib takes shared, static, or reloadable");
    }
  } else if (arg == "--emit-header") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    const fs::path raw = *value;
    std::error_code ec;
    const auto abs = fs::absolute(raw, ec);
    header_path = (ec ? raw : abs).lexically_normal();
  } else if (arg == "--test") {
    test_build = true;
  } else if (arg == "--bench") {
    bench_build = true;
  } else if (arg == "--no-incremental") {
    no_incremental = true;
  } else if (arg == "--verify-incremental") {
    // main() takes it off a build's arguments (verify_incremental.hpp).
    return RecordRequestFailure(source, "E0005",
                                "--verify-incremental works with build only");
  } else {
    return false;
  }
  return true;
}

bool FileRequest::ParsePathOption(const Argument& option, Source& source) {
  const auto& arg = option.spelling;
  if (arg == "--test-modules") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    test_modules_path = *value;
  } else if (arg == "-o" || arg == "--output") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    output = *value;
  } else if (arg == "--timings") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    timings_path = *value;
  } else if (arg == "--emit-deps") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    emit_deps_path = *value;
  } else if (arg.starts_with("--emit-deps=")) {
    emit_deps_path = arg.substr(12);
    if (emit_deps_path.empty()) {
      return RecordRequestFailure(source, "E0005",
                                  "missing value after --emit-deps=");
    }
  } else if (auto* path = file_export.Destination(arg)) {
    if (!path->empty()) {
      return RecordRequestFailure(source, "E0005",
                                  arg + " requires exactly one path");
    }
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    *path = *value;
    if (path->empty()) {
      return RecordRequestFailure(source, "E0005",
                                  arg + " requires exactly one path");
    }
  } else if (arg == "--emit-layout") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    layout_path =
        *value;  // H3.1b3 (D703): layout oracle input (D-C54)
  } else if (arg == "--module-root") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    module_root = *value;
  } else if (arg == "--std-root") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    std_root = *value;
  } else if (arg == "--source-plan") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    source_plan_path = *value;
  } else if (arg == "--cache-root") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    cache_root = *value;
  } else if (arg == "--target") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    target = *value;
  } else {
    return false;
  }
  return true;
}

bool FileRequest::ParseLimitOption(const Argument& option, Source& source) {
  const auto& arg = option.spelling;
  if (arg == "--error-limit") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    const auto limit = Agni::ParseCount(*value);
    if (!limit) {
      return RecordRequestFailure(
          source, "E0005",
          "--error-limit takes a decimal count (0 = unlimited)");
    }
    SetErrorLimit(*limit);
  } else if (arg == "--borrow-work-scale") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    const auto scale = Agni::ParseCount(*value);
    if (!scale) {
      return RecordRequestFailure(
          source, "E0005",
          "--borrow-work-scale takes a decimal multiplier (0 = unlimited)");
    }
    SetBorrowWorkScale(*scale);
  } else if (arg == "-j") {
    const auto value = option.Value(source);
    if (!value) {
      return false;
    }
    const auto count = Agni::ParseCount(*value);
    if (!count || *count == 0) {
      return RecordRequestFailure(source, "E0005",
                                  "-j takes a positive decimal thread count");
    }
    jobs = *count;
    SetFrontendJobs(jobs);  // P2 b3: the loader's prefetch too
  } else {
    return false;
  }
  return true;
}

bool FileRequest::ParseConsoleOption(const std::string& arg, Source& source) {
  if (arg.starts_with("--progress=")) {
    progress_flag = arg.substr(11);
    if (!progress::valid_value(progress_flag)) {
      return RecordRequestFailure(source, "E0005",
                                  "--progress takes auto, always or never");
    }
  } else if (arg.starts_with("--color=")) {
    color_flag = arg.substr(8);
    if (!valid_color_value(color_flag)) {
      return RecordRequestFailure(source, "E0005",
                                  "--color takes auto, always or never");
    }
  } else if (arg.starts_with("--diagnostic-style=")) {
    diagnostic_style_flag = arg.substr(19);
    if (!valid_diagnostic_style(diagnostic_style_flag)) {
      return RecordRequestFailure(
          source, "E0005",
          "--diagnostic-style takes auto, short, plain or rich");
    }
  } else if (arg.starts_with("--priority=")) {
    priority_flag = arg.substr(11);
    if (!ValidProcessPriority(priority_flag)) {
      return RecordRequestFailure(
          source, "E0005", "--priority takes below-normal, normal or high");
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
  } else {
    return false;
  }
  return true;
}

bool FileRequest::ParseOptions(int argc, char* const* argv, Source& source) {
  ReadDiagnosticPreferences(argc, argv);
  bool version_seen = false;
  static const std::set<std::string> kKnownCommands = {
      "help",  "--help", "-h",  "--version", "capabilities",
      "check", "build",  "run", "doc"};
  if (!kKnownCommands.contains(command)) {
    return RecordRequestFailure(
        source, "E0901",
        "command '" + command + "' is not implemented; use capabilities");
  }
  for (int i = 2; i < argc; ++i) {
    const Argument option{argv[i], i, argc, argv};
    const auto& arg = option.spelling;
    if (command == "capabilities" && arg == "--json") {
      json = true;
      continue;
    }
    if (command == "capabilities" && arg.starts_with('-') &&
        arg != "--format" && arg != "--target" && arg != "--daemon" &&
        arg != "--no-daemon" && !arg.starts_with("--color=") &&
        !arg.starts_with("--diagnostic-style=")) {
      return RecordRequestFailure(source, "E0005",
                                  "unknown capabilities option '" + arg + "'");
    }
    const bool matched =
        ParseReportOption(option, source, version_seen) ||
        ParseInstrumentationOption(arg, source) ||
        ParseLinkOption(arg, source) || ParseTargetOption(arg, source) ||
        ParseBackendOption(arg, source) || ParseOutputOption(option, source) ||
        ParsePathOption(option, source) || ParseLimitOption(option, source) ||
        ParseConsoleOption(arg, source);
    if (!source.m_Diagnostics.empty()) {
      return false;
    }
    if (matched) {
      continue;
    }
    if (arg.starts_with('-')) {
      return RecordRequestFailure(source, "E0005",
                                  "unknown option '" + arg + "'");
    } else if (input.empty()) {
      input = arg;
    } else {
      return RecordRequestFailure(source, "E0005",
                                  "only one source input is supported");
    }
  }
  const auto export_valid =
      file_export.Validate(command == "check" && !module_root.empty() &&
                           source_plan_path.empty() &&
                           test_modules_path.empty());
  if (!export_valid) {
    return RecordRequestFailure(source, "E0005", export_valid.error());
  }
  if (*export_valid) {
    // An export must validate the selector and reproduce every artifact on each
    // check.
    no_incremental = true;
  }
  if (version_seen && (!json || (command != "check" && command != "build"))) {
    return RecordRequestFailure(
        source, "E0005",
        "--diagnostics-version needs check or build with --format json");
  }
  return true;
}

bool FileRequest::ValidateCompilation(Source& source) {
  if (command == "doc") {
    // `doc` = check + doc checks (always on, D309), then the doc JSON
    // (history.md#crux-doc "Model + JSON"). `--format` names the doc output;
    // diagnostics go to stderr as human text so stdout carries only the JSON
    // (D318).
    if (human_format || !output.empty()) {
      return RecordRequestFailure(
          source, "E0005",
          "doc writes JSON (--format json, --out PATH) or a site (--format "
          "html --out DIR)");
    }
    if (html_format && doc_out.empty()) {
      return RecordRequestFailure(source, "E0005",
                                  "--format html needs --out DIR");
    }
    doc_command = doc_check = true;
    json = false;
    command = "check";
  } else if (!doc_out.empty()) {
    return RecordRequestFailure(source, "E0005",
                                "--out is a doc option (" +
                                    std::string(k_ToolName) +
                                    " doc FILE --out PATH.json)");
  } else if (html_format) {
    return RecordRequestFailure(source, "E0005",
                                "--format html is a doc option (" +
                                    std::string(k_ToolName) +
                                    " doc FILE --format html)");
  }
  if (command != "check" && command != "build" && command != "run") {
    return RecordRequestFailure(
        source, "E0901",
        "command '" + command + "' is not implemented; use capabilities");
  }
  if (doc_check && command != "check") {
    return RecordRequestFailure(source, "E0005",
                                "--doc-check is a check option (" +
                                    std::string(k_ToolName) +
                                    " check FILE --doc-check)");
  }
  if (check_conventions && command != "check") {
    return RecordRequestFailure(
        source, "E0005",
        "--check-conventions is a doc/check option (" + std::string(k_ToolName) +
            " doc|check FILE --check-conventions)");
  }
  if (strict_build && (source_plan_path.empty() ||
                       (command != "check" && command != "build"))) {
    return RecordRequestFailure(source, "E0005",
                                "--strict-build requires a project build");
  }
  if (lint_check && !strict_build && command != "check") {
    return RecordRequestFailure(source, "E0005",
                                "--lint is a check option (" +
                                    std::string(k_ToolName) +
                                    " check FILE --lint)");
  }
  if (deny_warnings && command != "check") {
    return RecordRequestFailure(source, "E0005",
                                "--deny-warnings is a check option (" +
                                    std::string(k_ToolName) +
                                    " check FILE --deny-warnings)");
  }
  if (explain_cache && command != "build" && command != "run") {
    return RecordRequestFailure(source, "E0005",
                                "--explain-cache is a build/run option");
  }
  return ValidateBuildOptions(source) && ValidateOutputs(source);
}

bool FileRequest::ValidateBuildOptions(Source& source) const {
  if (command == "check" && debug_level != LoweringOptions::Debug::None) {
    return RecordRequestFailure(
        source, "E0005", "--debug is a build option (check emits no code)");
  }
  if (command == "check" && opt_level >= 0) {
    return RecordRequestFailure(
        source, "E0005", "--opt-level is a build option (check emits no code)");
  }
  if (command == "check" && !lto.empty()) {
    return RecordRequestFailure(
        source, "E0005", "--lto is a build option (check emits no code)");
  }
  if (command == "check" && backend_flag_set) {
    return RecordRequestFailure(
        source, "E0005", "--backend is a build option (check emits no code)");
  }
  if (command == "check" && dev_shared_deps_flag.has_value()) {
    return RecordRequestFailure(
        source, "E0005",
        "--dev-shared-deps is a build option (check links nothing)");
  }
  if (backend != "auto" && backend != "fast" && backend != "llvm") {
    return RecordRequestFailure(
        source, "E0005", "--backend / AGNI_BACKEND must be auto, fast or llvm");
  }
  if (command == "check" && !sanitize.empty()) {
    return RecordRequestFailure(
        source, "E0005", "--sanitize is a build option (check emits no code)");
  }
  if (command == "check" &&
      (!link_libraries.empty() || !link_archives.empty() || link_cpp)) {
    return RecordRequestFailure(
        source, "E0005",
        "--link-lib/--link-archive are build options (check links nothing)");
  }
  // H7.0b (D919): objects only, so the commands that link or run refuse it.
  if (emit_obj && command != "build") {
    return RecordRequestFailure(
        source, "E0005",
        "--emit-obj is a build option (objects, no link or run)");
  }
  if (test_build && bench_build) {
    return RecordRequestFailure(source, "E0005",
                                "--test and --bench cannot be combined");
  }
  return true;
}

bool FileRequest::ValidateOutputs(Source& source) const {
  // RF2.a1 (D-C379): a library is a build mode; nothing to run, no test / fuzz
  // entry.
  const bool library = !library_kind.empty();
  if (library && (command != "build" || emit_obj || test_build || bench_build ||
                  !sanitize.empty())) {
    return RecordRequestFailure(
        source, "E0005",
        "--lib is a build option and takes no --emit-obj, --test, --bench or "
        "--sanitize");
  }
  if (!header_path.empty() && !library) {
    return RecordRequestFailure(
        source, "E0005", "--emit-header needs --lib shared|static|reloadable");
  }
  if (library_kind == "reloadable" && release) {
    return RecordRequestFailure(
        source, "E0005",
        "--lib reloadable is dev-only and cannot be used with --release");
  }
  if (emit_obj &&
      (emit_llvm || !sanitize.empty() || test_build || bench_build)) {
    return RecordRequestFailure(
        source, "E0005",
        "--emit-obj takes no --emit-llvm, --sanitize, --test or "
        "--bench (objects only)");
  }
  if (command == "run" && json) {
    return RecordRequestFailure(
        source, "E0005",
        "run has process output; use build --format json followed by "
        "the executable");
  }
  if (input.empty()) {
    return RecordRequestFailure(
        source, "E0005",
        "provide an .agni source file; use " + std::string(k_ToolName) +
            " for manifest builds");
  }
  if (fs::path(input).extension() == ".cx") {
    return RecordRequestFailure(source, "E0005",
                                "rename the source to use the .agni extension");
  }
  return true;
}

}  // namespace Agni
