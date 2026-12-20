#include "driver/checked_actions.h"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "doc/check.h"
#include "doc/html.h"
#include "doc/model.h"
#include "doc/source_texts.h"
#include "driver/build_identity.h"
#include "driver/dependencies.h"
#include "driver/file_export.h"
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/file_session.h"
#include "driver/layout_report.h"
#include "driver/noop_probe.h"
#include "driver/output_guard.h"
#include "driver/panic_gate.h"
#include "driver/warm_recheck.h"
#include "driver/warm_store.h"
#include "lint_policy.hpp"
#include "model/body_summaries.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "native_tools.hpp"
#include "noop.hpp"
#include "platform/files.h"
#include "progress.hpp"
#include "source/source_file.h"

namespace crux {
namespace {
namespace fs = std::filesystem;

void CheckLint(FileSession& session, const FilePlan& file_plan,
               Program& program) {
  const auto& file_request = session.file_request;
  const auto& exporter = file_request.file_export.exporter;
  auto& source = session.source;
  auto& active = session.active;
  auto& checks = session.checks;
  active = "lint";
  // Wave R6: lint_with_policy (src/lint.cpp) still throws std::runtime_error.
  try {
    for (auto& d : lint_with_policy(program, nullptr, file_request.strict_build,
                                    file_plan.source_plan.get(),
                                    exporter.generated_tree)) {
      (d.lint_level >= LintLevel::Error ? source.diagnostics : source.warnings)
          .push_back(std::move(d));
    }
  } catch (const std::runtime_error& error) {
    source.fail("E0005", "invalid lint policy: " + std::string(error.what()),
                {0, 0});
  }
  if (!source.diagnostics.empty()) {
    throw Stop{};
  }
  checks[active] = "passed";
  active.clear();
}

[[nodiscard]] std::expected<void, SummaryStale> CheckPanics(
    FileSession& session, const FilePlan& file_plan, Program& program) {
  auto& file_request = session.file_request;
  auto& source = session.source;
  auto& active = session.active;
  auto& checks = session.checks;
  // R6a-5 (D1009): opt-in; plain checks and builds never lower for it.
  if (file_request.panic_gate.entries.empty()) {
    source.fail("E0005", "--panic-allowlist needs --deny-panic-from", {0, 0});
  }
  active = "panics";
  file_request.panic_gate.release = file_plan.optimize;
  file_request.panic_gate.unsafe_checks = file_plan.unsafe_checks;
  if (const auto checked =
          CheckPanicReachability(program, source, file_request.panic_gate);
      !checked) {
    return std::unexpected(checked.error());
  }
  checks[active] = "passed";
  active.clear();
  return {};
}

void CheckDocumentation(FileSession& session, Program& program) {
  const auto& file_request = session.file_request;
  auto& source = session.source;
  auto& active = session.active;
  auto& checks = session.checks;
  if (file_request.doc_check) {
    // Opt-in (D309): plain checks and builds never build doc data.
    active = "docs";
    for (auto& d : doc::CheckDocs(program, file_request.std_root)) {
      (d.code.starts_with('W') ? source.warnings : source.diagnostics)
          .push_back(std::move(d));
    }
    if (!source.diagnostics.empty()) {
      throw Stop{};
    }
    checks[active] = "passed";
    active.clear();
  }
  if (file_request.check_conventions) {
    active = "conventions";
    for (auto& d : doc::CheckConventions(program, file_request.std_root)) {
      (d.code.starts_with('W') ? source.warnings : source.diagnostics)
          .push_back(std::move(d));
    }
    if (!source.diagnostics.empty()) {
      throw Stop{};
    }
    checks[active] = "passed";
    active.clear();
  }
}

int WriteDocumentation(FileSession& session, const FilePlan& file_plan,
                       Program& program, OutputGuard& output_guard) {
  auto& file_request = session.file_request;
  auto& source = session.source;
  auto& checks = session.checks;
  doc::SourceTexts sources;
  const auto text = doc::DocJson(program, file_plan.source_plan.get(),
                                 file_request.html_format ? &sources : nullptr);
  progress::stop();
  source.report(false, checks, "check",
                file_request.target);  // warnings, stderr
  if (file_request.html_format) {
    // Site pages from the same JSON (one source of truth, history.md#crux-doc
    // step 6).
    auto site = doc::RenderSite(text, sources);
    if (site.error) {
      source.fail("E0005", *site.error, {0, 0});
    }
    std::error_code root_ec;
    const auto abs_root = fs::absolute(file_request.doc_out, root_ec);
    const auto root =
        (root_ec ? file_request.doc_out : abs_root).lexically_normal();
    for (const auto& page :
         site.pages) {  // check every page before writing any
      const auto place = (root / fs::path(page.path)).lexically_normal();
      const auto inside = place.lexically_relative(
          root.has_filename() ? root : root.parent_path());
      if (fs::path(page.path).is_absolute() || inside.empty() ||
          *inside.begin() == "..") {
        source.fail("E0005",
                    "doc page path leaves the output directory: " + page.path,
                    {0, 0});
      }
      if (output_guard.Protects(place)) {
        source.fail("E0005", "doc output must not overwrite an input source",
                    {0, 0});
      }
    }
    for (const auto& page : site.pages) {
      WriteWholeFile((root / fs::path(page.path)).lexically_normal(),
                     page.html);
    }
    return 0;
  }
  if (file_request.doc_out.empty()) {
    std::cout << text;
  } else {
    std::error_code doc_ec;
    const auto abs_doc = fs::absolute(file_request.doc_out, doc_ec);
    file_request.doc_out =
        (doc_ec ? file_request.doc_out : abs_doc).lexically_normal();
    if (output_guard.Protects(file_request.doc_out)) {
      source.fail("E0005", "doc output must not overwrite an input source",
                  {0, 0});
    }
    WriteWholeFile(file_request.doc_out, text);
  }
  return 0;
}

void PublishModels(FileSession& session, Program& program,
                   OutputGuard& output_guard) {
  const auto& file_request = session.file_request;
  const auto& exporter = file_request.file_export.exporter;
  auto& source = session.source;
  auto& models = session.models;
  const auto artifacts = models->Render(program);
  for (const auto& [name, bytes] : artifacts) {
    const auto path = file_request.file_export.output / name;
    if (output_guard.Protects(path) ||
        (!file_request.timings_path.empty() &&
         SamePath(path, file_request.timings_path)) ||
        (!file_request.emit_deps_path.empty() &&
         SamePath(path, file_request.emit_deps_path)) ||
        (!file_request.layout_path.empty() &&
         SamePath(path, file_request.layout_path))) {
      source.fail("E0005", exporter.conflict + path.string(), {0, 0});
    }
  }
  std::error_code dir_ec;
  fs::create_directories(file_request.file_export.output, dir_ec);
  if (dir_ec) {
    source.fail("E9000",
                "cannot create export directory " +
                    file_request.file_export.output.string() + ": " +
                    dir_ec.message(),
                {0, 0});
  }
  for (const auto& [name, bytes] : artifacts) {
    const auto path = file_request.file_export.output / name;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) ||
        fs::file_size(path, ec) != bytes.size() ||
        ReadWholeFile(path) != bytes) {
      ReplaceFileContents(path, bytes);
    }
  }
}

int FinishCheck(FileSession& session, Program& program,
                OutputGuard& output_guard, WarmRecheck& warm,
                const BodySummaries* summaries) {
  const auto& file_request = session.file_request;
  auto& source = session.source;
  auto& models = session.models;
  auto& checks = session.checks;
  auto& timings = session.timings;
  // Parametric check only: generic function bodies are instantiated on demand
  // during `build` for reachable instances (matching Rust monomorphization).
  const bool denied_warnings =
      file_request.deny_warnings &&
      std::any_of(
          source.warnings.begin(), source.warnings.end(),
          [](const auto& d) { return d.lint_level != LintLevel::Info; });
  if (models && !denied_warnings) {
    PublishModels(session, program, output_guard);
  }
  progress::stop();
  source.report(file_request.json, checks, "check", file_request.target,
                std::cout, std::cerr, file_request.deny_warnings,
                file_request.version);
  for (const auto& unit : program.units) {
    for (const auto& f : unit->module.functions) {
      timings.counters.bodies_unparsed += f.lazy_body.end != 0 ? 1 : 0;
    }
  }
  if (!file_request.timings_path.empty()) {
    timings.counters.instance_verdict_hits =
        program.instance_verdict_checker_hits;
    timings.counters.instance_verdict_misses =
        program.instance_verdict_checker_misses;
    timings.counters.split_surface_cutoffs =
        summaries ? summaries->split_surface_cutoffs : 0;
    timings.counters.split_surface_invalidations =
        summaries ? summaries->split_surface_invalidations : 0;
    timings.counters.summary_view_edges = program.summary_view_edges;
    WriteWholeFile(file_request.timings_path,
                   timings.json(native_tools::IsLlvmMapped()));
  }
  if (!file_request.emit_deps_path.empty()) {
    WriteDepfile(
        file_request, file_request.emit_deps_path.string(),
        CollectDependencies(file_request, program, models != nullptr, {}));
  }
  StoreWarmProgram(warm, source, program);
  return denied_warnings ? 1 : 0;
}
}  // namespace

std::expected<std::optional<int>, SummaryStale> RunCheckedActions(
    FileSession& session, const FilePlan& file_plan, Program& program,
    const BuildIdentity& build_identity, const NoopProbe& input_probe,
    OutputGuard& output_guard, WarmRecheck& warm,
    const BodySummaries* summaries) {
  const auto& file_request = session.file_request;
  if (!file_request.layout_path.empty()) {
    WriteWholeFile(file_request.layout_path, LayoutReport(program));
  }
  if (file_request.lint_check) {
    CheckLint(session, file_plan, program);
    if (input_probe.hit && file_request.strict_build) {
      return std::optional<int>(
          ReuseOutput(session, build_identity.request, *input_probe.hit));
    }
  }
  if (!file_request.panic_gate.entries.empty() ||
      !file_request.panic_gate.allowlist_path.empty()) {
    if (const auto panics = CheckPanics(session, file_plan, program); !panics) {
      return std::unexpected(panics.error());
    }
  }
  CheckDocumentation(session, program);
  if (file_request.doc_command)
    return std::optional<int>(
        WriteDocumentation(session, file_plan, program, output_guard));
  if (file_request.command == "check")
    return std::optional<int>(
        FinishCheck(session, program, output_guard, warm, summaries));
  return std::optional<int>(std::nullopt);
}
}  // namespace crux
