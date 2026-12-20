#include "cli/doc_command.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "borrow/check.h"
#include "cli/compiler_inputs.h"
#include "cli/compiler_transport.h"
#include "cli/project_build.h"
#include "cli/project_options.h"
#include "cli/project_report.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "doc/check.h"
#include "model/module.h"
#include "modules/load.h"
#include "modules/SourcePlan.hpp"
#include "package/features.h"
#include "platform/files.h"
#include "platform/subprocess.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "syntax/token.h"
#include "target.hpp"

namespace crux::cli {
namespace fs = std::filesystem;
namespace cp = crux::project;
namespace {
// `agni doc --open`: hands `target` to the desktop opener and returns at once.
// The opener is never waited on (xdg-open may block until the browser exits);
// POSIX double-forks so no zombie is left, Windows spawns detached. False =
// Windows could not spawn it, or the POSIX fork failed; an `execlp` failure in
// the POSIX grandchild is not seen (true), since nothing waits on it.
bool OpenDetached(const std::string& opener, const std::string& target) {
#ifdef _WIN32
  // The CRT joins argv unquoted; a site path holds no `"` on Windows.
  const std::string quoted = "\"" + target + "\"";
  return _spawnlp(_P_DETACH, opener.c_str(), opener.c_str(), quoted.c_str(),
                  nullptr) != -1;
#else
  const pid_t child = fork();
  if (child < 0) {
    return false;
  }
  if (child == 0) {
    setsid();
    if (fork() == 0) {
      const int null = ::open("/dev/null", O_RDWR);
      if (null >= 0) {
        dup2(null, 0);
        dup2(null, 1);
        dup2(null, 2);
      }
      execlp(opener.c_str(), opener.c_str(), target.c_str(),
             static_cast<char*>(nullptr));
    }
    _exit(0);
  }
  int status = 0;
  waitpid(child, &status, 0);
  return true;
#endif
}
}  // namespace

std::expected<bool, project::Error> EmitConventionViolations(
    const ProjectBuild& build, const project::FeatureSets& feature_sets,
    ProjectReport& report) {
  const auto& graph = build.package_graph;
  const auto& options = build.options;
  if (!options.check.check_conventions) {
    return false;
  }
  const auto& entry_pkg = graph.packages.at(graph.entry);
  const auto read =
      crux::ReadBounded(entry_pkg.entry, size_t{256} * 1024 * 1024);
  if (read.status != crux::BoundedRead::kOk) {
    return std::unexpected(project::Error(
        "PKG0002", "cannot read entry source: " + entry_pkg.entry.string()));
  }
  const auto plan_text_res =
      cp::TryRenderSourcePlan(graph, feature_sets, build.profile_chain);
  if (!plan_text_res) {
    return std::unexpected(plan_text_res.error());
  }
  const std::string& plan_text = *plan_text_res;
  std::vector<crux::Diagnostic> findings;
  crux::ClearThreadBail();
  const auto bail_error = []() {
    const bool cancelled =
        crux::CurrentThreadBail() == crux::ThreadBailKind::kCancelled;
    crux::ClearThreadBail();
    return std::unexpected(project::Error(
        "PKG0002", cancelled ? "compilation cancelled" : "compilation stopped"));
  };
#if defined(__cpp_exceptions)
  // Wave R6g-final: auto-eliminated under -fno-exceptions
  try {
#endif
    crux::Source src{entry_pkg.entry.string(), read.text, {}};
    if (!src.try_validate()) {
      return std::unexpected(project::Error("PKG0002", "compilation stopped"));
    }
    const auto sp = crux::try_read_source_plan(src, fs::path(), &plan_text);
    if (!sp) {
      return std::unexpected(project::Error("PKG0002", "compilation stopped"));
    }
    std::vector<crux::Token> tokens;
    crux::Module mod;
    if (!crux::TryLex(src, tokens) || !crux::TryParse(src, tokens, mod)) {
      return std::unexpected(project::Error("PKG0002", "compilation stopped"));
    }
    auto prog =
        crux::LoadProgram(src, std::move(mod), entry_pkg.entry.parent_path(),
                          sp.get(), build.selected);
    if (crux::HasThreadBail()) {
      return bail_error();
    }
    crux::check(prog, false);
    if (crux::HasThreadBail()) {
      return bail_error();
    }
    uint64_t borrow_work = 0;
    if (!crux::TryCheckBorrows(prog, borrow_work) || crux::HasThreadBail()) {
      return bail_error();
    }
    findings = crux::doc::CheckConventions(prog);
    if (crux::HasThreadBail()) {
      return bail_error();
    }
#if defined(__cpp_exceptions)
  } catch (const crux::Stop& e) {
    crux::ClearThreadBail();
    return std::unexpected(project::Error("PKG0002", e.what()));
  }
#endif
  if (findings.empty()) {
    return false;
  }
  std::string first_msg;
  for (const auto& f : findings) {
    const std::string line_msg = "error[" + f.code + "]: " + f.message;
    if (first_msg.empty()) {
      first_msg = line_msg;
    }
    if (!report.json && !options.quiet) {
      std::cerr << line_msg << "\n";
    }
  }
  report.Emit(1, "PKG0010",
              std::to_string(findings.size()) +
                  " convention violation(s): " + first_msg);
  return true;
}

std::expected<int, project::Error> RunDocCommand(
    const ProjectBuild& build, const project::FeatureSets& feature_sets,
    ProjectReport& report) {
  const auto& options = build.options;
  const auto& root = build.root;
  const auto& custom_cache_root = build.custom_cache_root;
  const bool custom_cache = !custom_cache_root.empty();
  const auto& graph = *report.graph;
  const auto& entry = graph.packages.at(graph.entry);
  const auto doc_state_dir = std::string(".agni");
  if (!custom_cache) {
    if (const auto ok = crux::TryRequireNoLinks(
            root, fs::path(doc_state_dir) / "compiler", "cache directory");
        !ok) {
      return std::unexpected(project::Error("PKG0002", ok.error()));
    }
  }
  const auto cache_root =
      custom_cache ? custom_cache_root : (root / doc_state_dir / "compiler");
  fs::path site;
  if (options.doc_out.empty()) {
    site = (root / "build" / "doc").lexically_normal();
  } else {
    std::error_code ec;
    const auto abs_out = fs::absolute(options.doc_out, ec);
    if (ec) {
      return std::unexpected(
          project::Error("PKG0002", "cannot resolve --out path"));
    }
    site = abs_out.lexically_normal();
  }
  const auto plan_text_res =
      cp::TryRenderSourcePlan(graph, feature_sets, build.profile_chain);
  if (!plan_text_res) {
    return std::unexpected(plan_text_res.error());
  }
  auto plan = crux::cli::PlanFile::Create(*plan_text_res);
  if (!plan) {
    const std::string code =
        plan.error().code.empty() ? std::string("PKG0002") : plan.error().code;
    report.Emit(1, code, plan.error().what());
    return 1;
  }
  std::vector<std::string> command{build.transport.compiler.string(),
                                   "doc",
                                   entry.entry.string(),
                                   "--source-plan",
                                   plan->Path().string(),
                                   "--cache-root",
                                   cache_root.string(),
                                   "--target",
                                   build.selected.name,
                                   "--format",
                                   "html",
                                   "--out",
                                   site.string()};
  if (!options.build.error_limit.empty()) {
    command.insert(command.end(), {"--error-limit", options.build.error_limit});
  }
  if (!options.priority_flag.empty()) {
    command.push_back("--priority=" + options.priority_flag);
  }
  const auto start = std::chrono::steady_clock::now();
  auto captured = crux::TryCaptureProcess(command, SIZE_MAX, false, 0, nullptr,
                                          nullptr,
                                          &build.transport.diag_environment);
  if (!captured) {
    return std::unexpected(project::Error("PKG0002", captured.error()));
  }
  report.compiler = std::move(*captured);
  report.phases.push_back(
      {"compiler_doc", crux::cli::ElapsedMilliseconds(start), std::nullopt});
  const int code = report.compiler->exit_code;
  if (code == 0 && options.open_site) {
    // Hand index.html to the desktop's default browser, detached (never waited
    // on).
#ifdef _WIN32
    const std::string opener = "explorer.exe";
#elif defined(__APPLE__)
    const std::string opener = "open";
#else
    const std::string opener = "xdg-open";
#endif
    // No desktop opener: the site is written; the path is in the report.
    (void)OpenDetached(opener, (site / "index.html").string());
  }
  if (code == 0) {
    const auto violations =
        EmitConventionViolations(build, feature_sets, report);
    if (!violations) {
      return std::unexpected(violations.error());
    }
    if (*violations) {
      return 1;
    }
  }
  report.Emit(code);
  return code;
}
}  // namespace crux::cli
