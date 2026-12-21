#include "cli/DocCommand.hpp"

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

#include "borrow/Check.hpp"
#include "cli/CompilerInputs.hpp"
#include "cli/CompilerTransport.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "diagnostics/Recovery.hpp"
#include "doc/Check.hpp"
#include "model/Module.hpp"
#include "modules/Load.hpp"
#include "modules/SourcePlan.hpp"
#include "package/Features.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni::cli {
namespace fs = std::filesystem;
namespace cp = Agni::Project;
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

std::expected<bool, Project::Error> EmitConventionViolations(
    const ProjectBuild& build, const Project::FeatureSets& feature_sets,
    ProjectReport& report) {
  const auto& graph = build.package_graph;
  const auto& options = build.options;
  if (!options.check.check_conventions) {
    return false;
  }
  const auto& entry_pkg = graph.m_Packages.at(graph.m_Entry);
  const auto read =
      Agni::ReadBounded(entry_pkg.m_Entry, size_t{256} * 1024 * 1024);
  if (read.m_Status != Agni::BoundedRead::Status::Ok) {
    return std::unexpected(Project::Error(
        "PKG0002", "cannot read entry source: " + entry_pkg.m_Entry.string()));
  }
  const auto plan_text_res =
      cp::TryRenderSourcePlan(graph, feature_sets, build.profile_chain);
  if (!plan_text_res) {
    return std::unexpected(plan_text_res.error());
  }
  const std::string& plan_text = *plan_text_res;
  std::vector<Agni::Diagnostic> findings;
  Agni::ClearThreadBail();
  const auto bail_error = []() {
    const bool cancelled =
        Agni::CurrentThreadBail() == Agni::ThreadBailKind::Cancelled;
    Agni::ClearThreadBail();
    return std::unexpected(Project::Error(
        "PKG0002", cancelled ? "compilation cancelled" : "compilation stopped"));
  };
    Agni::Source src{entry_pkg.m_Entry.string(), read.m_Text, {}};
    if (!src.TryValidate()) {
      return std::unexpected(Project::Error("PKG0002", "compilation stopped"));
    }
    const auto sp = Agni::TryReadSourcePlan(src, fs::path(), &plan_text);
    if (!sp) {
      return std::unexpected(Project::Error("PKG0002", "compilation stopped"));
    }
    std::vector<Agni::Token> tokens;
    Agni::Module mod;
    if (!Agni::TryLex(src, tokens) || !Agni::TryParse(src, tokens, mod)) {
      return std::unexpected(Project::Error("PKG0002", "compilation stopped"));
    }
    auto prog =
        Agni::LoadProgram(src, std::move(mod), entry_pkg.m_Entry.parent_path(),
                          sp.get(), build.selected);
    if (Agni::HasThreadBail()) {
      return bail_error();
    }
    Agni::Check(prog, false);
    if (Agni::HasThreadBail()) {
      return bail_error();
    }
    uint64_t borrow_work = 0;
    if (!Agni::TryCheckBorrows(prog, borrow_work) || Agni::HasThreadBail()) {
      return bail_error();
    }
    findings = Agni::Doc::CheckConventions(prog);
    if (Agni::HasThreadBail()) {
      return bail_error();
    }
  if (findings.empty()) {
    return false;
  }
  std::string first_msg;
  for (const auto& f : findings) {
    const std::string line_msg = "error[" + f.m_Code + "]: " + f.m_Message;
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

std::expected<int, Project::Error> RunDocCommand(
    const ProjectBuild& build, const Project::FeatureSets& feature_sets,
    ProjectReport& report) {
  const auto& options = build.options;
  const auto& root = build.root;
  const auto& custom_cache_root = build.custom_cache_root;
  const bool custom_cache = !custom_cache_root.empty();
  const auto& graph = *report.graph;
  const auto& entry = graph.m_Packages.at(graph.m_Entry);
  const auto doc_state_dir = std::string(".agni");
  if (!custom_cache) {
    if (const auto ok = Agni::TryRequireNoLinks(
            root, fs::path(doc_state_dir) / "compiler", "cache directory");
        !ok) {
      return std::unexpected(Project::Error("PKG0002", ok.error()));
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
          Project::Error("PKG0002", "cannot resolve --out path"));
    }
    site = abs_out.lexically_normal();
  }
  const auto plan_text_res =
      cp::TryRenderSourcePlan(graph, feature_sets, build.profile_chain);
  if (!plan_text_res) {
    return std::unexpected(plan_text_res.error());
  }
  auto plan = Agni::cli::PlanFile::Create(*plan_text_res);
  if (!plan) {
    const std::string code =
        plan.error().m_Code.empty() ? std::string("PKG0002") : plan.error().m_Code;
    report.Emit(1, code, plan.error().what());
    return 1;
  }
  std::vector<std::string> command{build.transport.compiler.string(),
                                   "doc",
                                   entry.m_Entry.string(),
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
  auto captured = Agni::TryCaptureProcess(command, SIZE_MAX, false, 0, nullptr,
                                          nullptr,
                                          &build.transport.diag_environment);
  if (!captured) {
    return std::unexpected(Project::Error("PKG0002", captured.error()));
  }
  report.compiler = std::move(*captured);
  report.phases.push_back(
      {"compiler_doc", Agni::cli::ElapsedMilliseconds(start), std::nullopt});
  const int code = report.compiler->m_ExitCode;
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
}  // namespace Agni::cli
