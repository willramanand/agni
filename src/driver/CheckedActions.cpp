#include "driver/CheckedActions.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "doc/Check.hpp"
#include "doc/Html.hpp"
#include "doc/Model.hpp"
#include "doc/SourceTexts.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FileExport.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/LayoutReport.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/OutputGuard.hpp"
#include "driver/PanicGate.hpp"
#include "driver/WarmRecheck.hpp"
#include "driver/WarmStore.hpp"
#include "lint_policy.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "native_tools.hpp"
#include "noop.hpp"
#include "platform/Files.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
namespace fs = std::filesystem;

bool RecordError(Source& source, std::string code, std::string message) {
  RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0},
                                   source.Locate({0, 0})});
  return false;
}

bool CheckLint(FileSession& session, const FilePlan& file_plan,
               Program& program) {
  const auto& file_request = session.file_request;
  const auto& exporter = file_request.file_export.exporter;
  auto& source = session.source;
  auto& active = session.active;
  auto& checks = session.checks;
  active = "lint";
  if (auto lint_diags = try_lint_with_policy(
          program, nullptr, file_request.strict_build,
          file_plan.source_plan.get(), exporter.generated_tree);
      !lint_diags) {
    return RecordError(source, "E0005",
                       "invalid lint policy: " + lint_diags.error());
  } else {
    for (auto& d : *lint_diags) {
      (d.m_LintLevel >= LintLevel::Error ? source.m_Diagnostics : source.m_Warnings)
          .push_back(std::move(d));
    }
  }
  if (!source.m_Diagnostics.empty()) {
    return false;
  }
  checks[active] = "passed";
  active.clear();
  return true;
}

[[nodiscard]] std::expected<void, SummaryStale> CheckPanics(
    FileSession& session, const FilePlan& file_plan, Program& program) {
  auto& file_request = session.file_request;
  auto& source = session.source;
  auto& active = session.active;
  auto& checks = session.checks;
  // R6a-5 (D1009): opt-in; plain checks and builds never lower for it.
  if (file_request.panic_gate.entries.empty()) {
    RecordError(source, "E0005", "--panic-allowlist needs --deny-panic-from");
    return {};
  }
  active = "panics";
  file_request.panic_gate.release = file_plan.optimize;
  file_request.panic_gate.unsafe_checks = file_plan.unsafe_checks;
  if (const auto checked =
          CheckPanicReachability(program, source, file_request.panic_gate);
      !checked) {
    return std::unexpected(checked.error());
  }
  if (!source.m_Diagnostics.empty()) {
    return {};
  }
  checks[active] = "passed";
  active.clear();
  return {};
}

bool CheckDocumentation(FileSession& session, Program& program) {
  const auto& file_request = session.file_request;
  auto& source = session.source;
  auto& active = session.active;
  auto& checks = session.checks;
  if (file_request.doc_check) {
    // Opt-in (D309): plain checks and builds never build doc data.
    active = "docs";
    for (auto& d : Doc::CheckDocs(program, file_request.std_root)) {
      (d.m_Code.starts_with('W') ? source.m_Warnings : source.m_Diagnostics)
          .push_back(std::move(d));
    }
    if (!source.m_Diagnostics.empty()) {
      return false;
    }
    checks[active] = "passed";
    active.clear();
  }
  if (file_request.check_conventions) {
    active = "conventions";
    for (auto& d : Doc::CheckConventions(program, file_request.std_root)) {
      (d.m_Code.starts_with('W') ? source.m_Warnings : source.m_Diagnostics)
          .push_back(std::move(d));
    }
    if (!source.m_Diagnostics.empty()) {
      return false;
    }
    checks[active] = "passed";
    active.clear();
  }
  return true;
}

int WriteDocumentation(FileSession& session, const FilePlan& file_plan,
                       Program& program, OutputGuard& output_guard) {
  auto& file_request = session.file_request;
  auto& source = session.source;
  auto& checks = session.checks;
  Doc::SourceTexts sources;
  const auto text = Doc::DocJson(program, file_plan.source_plan.get(),
                                 file_request.html_format ? &sources : nullptr);
  progress::stop();
  source.Report(false, checks, "check",
                file_request.target);  // warnings, stderr
  if (file_request.html_format) {
    // Site pages from the same JSON (one source of truth, history.md#crux-doc
    // step 6).
    auto site = Doc::RenderSite(text, sources);
    if (site.m_Error) {
      RecordError(source, "E0005", *site.m_Error);
      return 1;
    }
    std::error_code root_ec;
    const auto abs_root = fs::absolute(file_request.doc_out, root_ec);
    const auto root =
        (root_ec ? file_request.doc_out : abs_root).lexically_normal();
    for (const auto& page :
         site.m_Pages) {  // check every page before writing any
      const auto place = (root / fs::path(page.m_Path)).lexically_normal();
      const auto inside = place.lexically_relative(
          root.has_filename() ? root : root.parent_path());
      if (fs::path(page.m_Path).is_absolute() || inside.empty() ||
          *inside.begin() == "..") {
        RecordError(source, "E0005",
                    "doc page path leaves the output directory: " + page.m_Path);
        return 1;
      }
      if (output_guard.Protects(place)) {
        RecordError(source, "E0005",
                    "doc output must not overwrite an input source");
        return 1;
      }
    }
    for (const auto& page : site.m_Pages) {
      if (auto wr = TryWriteWholeFile(
              (root / fs::path(page.m_Path)).lexically_normal(), page.m_Html);
          !wr) {
        RecordError(source, "E9000", wr.error());
        return 1;
      }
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
      RecordError(source, "E0005",
                  "doc output must not overwrite an input source");
      return 1;
    }
    if (auto wr = TryWriteWholeFile(file_request.doc_out, text); !wr) {
      RecordError(source, "E9000", wr.error());
      return 1;
    }
  }
  return 0;
}

bool PublishModels(FileSession& session, Program& program,
                   OutputGuard& output_guard) {
  const auto& file_request = session.file_request;
  const auto& exporter = file_request.file_export.exporter;
  auto& source = session.source;
  auto& models = session.models;
  const auto artifacts = models->Render(program);
  if (!source.m_Diagnostics.empty()) {
    return false;
  }
  for (const auto& [name, bytes] : artifacts) {
    const auto path = file_request.file_export.output / name;
    if (output_guard.Protects(path) ||
        (!file_request.timings_path.empty() &&
         SamePath(path, file_request.timings_path)) ||
        (!file_request.emit_deps_path.empty() &&
         SamePath(path, file_request.emit_deps_path)) ||
        (!file_request.layout_path.empty() &&
         SamePath(path, file_request.layout_path))) {
      return RecordError(source, "E0005", exporter.conflict + path.string());
    }
  }
  std::error_code dir_ec;
  fs::create_directories(file_request.file_export.output, dir_ec);
  if (dir_ec) {
    return RecordError(source, "E9000",
                       "cannot create export directory " +
                           file_request.file_export.output.string() + ": " +
                           dir_ec.message());
  }
  for (const auto& [name, bytes] : artifacts) {
    const auto path = file_request.file_export.output / name;
    std::error_code ec;
    bool matches = false;
    if (fs::is_regular_file(path, ec) && !ec) {
      const auto existing_size = fs::file_size(path, ec);
      if (!ec && existing_size == bytes.size()) {
        auto existing = TryReadWholeFile(path);
        if (!existing) {
          return RecordError(source, "E9000", existing.error());
        }
        matches = (*existing == bytes);
      }
    }
    if (!matches) {
      if (auto wr = TryReplaceFileContents(path, bytes); !wr) {
        return RecordError(source, "E9000", wr.error());
      }
    }
  }
  return true;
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
          source.m_Warnings.begin(), source.m_Warnings.end(),
          [](const auto& d) { return d.m_LintLevel != LintLevel::Info; });
  if (models && !denied_warnings) {
    if (!PublishModels(session, program, output_guard)) {
      return 1;
    }
  }
  progress::stop();
  source.Report(file_request.json, checks, "check", file_request.target,
                std::cout, std::cerr, file_request.deny_warnings,
                file_request.version);
  for (const auto& unit : program.m_Units) {
    for (const auto& f : unit->m_Module.m_Functions) {
      timings.counters.bodies_unparsed += f.m_LazyBody.m_End != 0 ? 1 : 0;
    }
  }
  if (!file_request.timings_path.empty()) {
    timings.counters.instance_verdict_hits =
        program.m_InstanceVerdictCheckerHits;
    timings.counters.instance_verdict_misses =
        program.m_InstanceVerdictCheckerMisses;
    timings.counters.split_surface_cutoffs =
        summaries ? summaries->m_SplitSurfaceCutoffs : 0;
    timings.counters.split_surface_invalidations =
        summaries ? summaries->m_SplitSurfaceInvalidations : 0;
    timings.counters.summary_view_edges = program.m_SummaryViewEdges;
    if (auto wr = TryWriteWholeFile(file_request.timings_path,
                                    timings.json(native_tools::IsLlvmMapped()));
        !wr) {
      RecordError(source, "E9000", wr.error());
      return 1;
    }
  }
  if (!file_request.emit_deps_path.empty()) {
    if (auto dep = WriteDepfile(
            file_request, file_request.emit_deps_path.string(),
            CollectDependencies(file_request, program, models != nullptr, {}));
        !dep) {
      RecordError(source, "E9000", dep.error());
      return 1;
    }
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
    if (auto wr = TryWriteWholeFile(file_request.layout_path,
                                    LayoutReport(program));
        !wr) {
      RecordError(session.source, "E9000", wr.error());
      return std::optional<int>(1);
    }
  }
  if (file_request.lint_check) {
    if (!CheckLint(session, file_plan, program)) {
      return std::optional<int>(1);
    }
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
    if (!session.source.m_Diagnostics.empty()) {
      return std::optional<int>(1);
    }
  }
  if (!CheckDocumentation(session, program)) {
    return std::optional<int>(1);
  }
  if (file_request.doc_command)
    return std::optional<int>(
        WriteDocumentation(session, file_plan, program, output_guard));
  if (file_request.command == "check")
    return std::optional<int>(
        FinishCheck(session, program, output_guard, warm, summaries));
  return std::optional<int>(std::nullopt);
}
}  // namespace Agni
