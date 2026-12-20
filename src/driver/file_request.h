#ifndef AGNI_SRC_DRIVER_FILE_REQUEST_H_
#define AGNI_SRC_DRIVER_FILE_REQUEST_H_

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "codegen/panic_gate.hpp"
#include "diagnostics/diagnostic.h"
#include "driver/file_export.h"
#include "lowering/api/options.h"

namespace crux {
struct Source;

// Options for one file-driver attempt. The exporter outlives this request.
// Keep partial settings available to report malformed invocations. No parsed
// program, cache state, or generated artifact belongs to this record.
struct FileRequest {
  FileRequest(int argc, char* const* argv, const FileExporter& exporter);
  void ParseOptions(int argc, char* const* argv, Source& source);

  // Resolve doc as a check with separate publication. Call only for commands
  // that consume a source file, after handling help, version and capabilities.
  void ValidateCompilation(Source& source);

  bool json = false, release = false, trace_resources = false,
       error_traces = false, emit_llvm = false, emit_obj = false,
       doc_check = false, check_conventions = false, lint_check = false,
       strict_build = false, deny_warnings = false;
  bool human_format = false, html_format = false, doc_command = false;
  bool link_cpp = false;
  // L3 (D639): `--test` builds the test runner executable
  // (LoweringOptions::test).
  bool test_build = false;
  // VG (G1b): `--bench` builds the bench runner executable
  // (LoweringOptions::bench).
  bool bench_build = false;
  bool backend_flag_set = false;
  std::optional<bool> dev_shared_deps_flag;
  std::optional<bool> unsafe_checks_flag;
  bool verbose = false;
  bool explain_cache = false;
  std::string command, target;
  std::filesystem::path input, output, timings_path, emit_deps_path,
      module_root, source_plan_path, doc_out, std_root, layout_path;
  FileExport file_export;
  std::filesystem::path cache_root =
      std::filesystem::path(".agni") / "compiler";
  // -j: codegen worker threads (D37); 0 = default_workers (one per hardware
  // thread).
  std::size_t jobs = 0;
  DiagnosticVersion version = DiagnosticVersion::v11;
  LoweringOptions::Debug debug_level = LoweringOptions::Debug::None;
  // H1.5: `--sanitize=` set (empty = off); slice 5d: `--fuzz-target=` (fuzzer
  // sets only).
  std::string sanitize, fuzz_target;
  // RF2.a1 (history.md#library-output): `--lib shared|static`; empty =
  // executable.
  std::string library_kind;
  // RF2.b1: `--emit-header PATH` (with --lib): the C header of the exports.
  std::filesystem::path header_path;
  // R6a.8: `--link-lib=NAME` system libraries, in first-use order.
  std::vector<std::string> link_libraries;
  // VG G3a/G3b: `--link-archive=PATH` static archives and `--link-cpp`.
  std::vector<std::string> link_archives;
  // P2 b8 kill switch: `--no-incremental` / AGNI_NO_INCREMENTAL=1 reads no
  // cache (input-manifest no-op, module summaries, CGU manifest), so every CGU
  // is built and linked as a clean build would; the records are still written.
  bool no_incremental;
  // H2.4a (D581): `--unsafe-checks=on|off`; unset = on at O0, off at O2
  // (--release). P2 a6 (D-P2.35): `--opt-level=0|1|2|3`; unset = 2 with
  // --release, else 0. The level picks the code generator's recipe; --release
  // keeps picking the profile (unsafe-checks default, source-plan chain,
  // @build::profile).
  int opt_level = -1;
  // `--test-modules FILE`: root-package modules (one logical name per line) the
  // entry may never import, loaded anyway so their tests run.
  std::string test_modules_path;
  std::string lto;
  std::string backend;
  // R6a-5: `--deny-panic-from=SYM,..` / `--panic-allowlist=FILE`
  // (codegen/panic_gate.hpp).
  PanicGateOptions panic_gate;
  // H5.3b: `--profile=NAME` (custom names inherit release with --release, else
  // dev) and
  // `--feature=NAME` (single-file builds: declares + enables, D-H5.12).
  std::string profile;
  std::vector<std::string> features;
  // `--declare-feature=NAME`: declared, off; any one makes undeclared names
  // E0804 (D-C303).
  std::vector<std::string> declared_features;
  // H5.2: `--cpu=NAME` and `--target-feature=+a,-b` (repeatable, in order).
  std::string cpu;
  std::vector<std::string> target_feature_changes;
  std::vector<std::pair<std::string, std::string>> remap;
  // `--progress=auto|always|never` (progress.hpp); empty = AGNI_PROGRESS, else
  // auto.
  std::string progress_flag;
  std::string color_flag;
  std::string diagnostic_style_flag;
  std::string priority_flag;

 private:
  struct Argument;
  void ValidateBuildOptions(Source& source) const;
  void ValidateOutputs(Source& source) const;
  bool ParseReportOption(const Argument& option, Source& source,
                         bool& version_seen);
  bool ParseInstrumentationOption(const std::string& arg, Source& source);
  bool ParseLinkOption(const std::string& arg, Source& source);
  bool ParseTargetOption(const std::string& arg, Source& source);
  bool ParseBackendOption(const std::string& arg, Source& source);
  bool ParseOutputOption(const Argument& option, Source& source);
  bool ParsePathOption(const Argument& option, Source& source);
  bool ParseLimitOption(const Argument& option, Source& source);
  bool ParseConsoleOption(const std::string& arg, Source& source);
  void ReadDiagnosticPreferences(int argc, char* const* argv);
};
}  // namespace crux

#endif  // AGNI_SRC_DRIVER_FILE_REQUEST_H_
