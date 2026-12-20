#include "cli/doc_command.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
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
#include "doc/check.h"
#include "modules/load.h"
#include "modules/SourcePlan.hpp"
#include "package/features.h"
#include "platform/files.h"
#include "platform/subprocess.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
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

bool EmitConventionViolations(const ProjectBuild& build,
                              const project::FeatureSets& feature_sets,
                              ProjectReport& report) {
  const auto& graph = build.package_graph;
  const auto& options = build.options;
  if (!options.check.check_conventions) {
    return false;
  }
  const auto& entry_pkg = graph.packages.at(graph.entry);
  const std::string plan_text =
      cp::RenderSourcePlan(graph, feature_sets, build.profile_chain);
  crux::Source src{
      entry_pkg.entry.string(), crux::ReadWholeFile(entry_pkg.entry), {}};
  src.validate();
  const auto sp = crux::read_source_plan(src, fs::path(), &plan_text);
  auto tokens = crux::Lex(src);
  auto mod = crux::Parse(src, tokens);
  auto prog =
      crux::LoadProgram(src, std::move(mod), entry_pkg.entry.parent_path(),
                        sp.get(), build.selected);
  crux::check(prog, false);
  uint64_t borrow_work = 0;
  crux::check_borrows(prog, borrow_work);
  const auto findings = crux::doc::CheckConventions(prog);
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

int RunDocCommand(const ProjectBuild& build,
                  const project::FeatureSets& feature_sets,
                  ProjectReport& report) {
  const auto& options = build.options;
  const auto& root = build.root;
  const auto& custom_cache_root = build.custom_cache_root;
  const bool custom_cache = !custom_cache_root.empty();
  const auto& graph = *report.graph;
  const auto& entry = graph.packages.at(graph.entry);
  const auto doc_state_dir = std::string(".agni");
  if (!custom_cache) {
    crux::RequireNoLinks(root, fs::path(doc_state_dir) / "compiler",
                         "cache directory");
  }
  const auto cache_root =
      custom_cache ? custom_cache_root : (root / doc_state_dir / "compiler");
  const auto site = (options.doc_out.empty() ? root / "build" / "doc"
                                             : fs::absolute(options.doc_out))
                        .lexically_normal();
  auto plan = crux::cli::PlanFile::Create(
      cp::RenderSourcePlan(graph, feature_sets, build.profile_chain));
  if (!plan) {
    report.Emit(1, plan.error().code, plan.error().what());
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
  report.compiler =
      crux::CaptureProcess(command, SIZE_MAX, false, 0, nullptr, nullptr,
                           &build.transport.diag_environment);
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
  if (code == 0 && EmitConventionViolations(build, feature_sets, report)) {
    return 1;
  }
  report.Emit(code);
  return code;
}
}  // namespace crux::cli
