#include "cli/program_run.h"

#include <chrono>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#else
#include <signal.h>
#endif

#include "cli/project_report.h"
#include "cli/relay.h"
#include "cli/symbolize_support.h"
#include "platform/files.h"
#include "platform/subprocess.h"
#include "support/tool_name.h"

namespace crux::cli {
namespace fs = std::filesystem;
namespace {
#ifdef _WIN32
BOOL WINAPI IgnoreInterrupt(DWORD event) {
  return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT;
}
#else
void IgnoreInterrupt(int) {}
#endif
// Ctrl-C in the console reaches both Agni and an inheriting child (libFuzzer):
// Agni keeps waiting while the child writes its final report, then returns the
// child's status. A handler, not SIG_IGN / a NULL console handler, so the child
// does not inherit the ignore.
class InterruptGuard {
#ifndef _WIN32
  struct sigaction previous_{};
#endif

 public:
  InterruptGuard() {
#ifdef _WIN32
    SetConsoleCtrlHandler(IgnoreInterrupt, TRUE);
#else
    struct sigaction action{};
    action.sa_handler = IgnoreInterrupt;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, &previous_);
#endif
  }
  InterruptGuard(const InterruptGuard&) = delete;
  InterruptGuard& operator=(const InterruptGuard&) = delete;
  ~InterruptGuard() {
#ifdef _WIN32
    SetConsoleCtrlHandler(IgnoreInterrupt, FALSE);
#else
    sigaction(SIGINT, &previous_, nullptr);
#endif
  }
};
}  // namespace

std::expected<int, project::Error> ProgramRun::Execute(
    CompileResult& out) const {
  if (command == "run" || command == "test") {
    const auto phase_start = std::chrono::steady_clock::now();
    std::vector<std::string> run{destination.string()};
    run.insert(run.end(), arguments.begin(), arguments.end());
    auto res = crux::TryCaptureProcess(run, kProgramOutputLimit, false, 0,
                                       nullptr, nullptr, nullptr, nullptr,
                                       false, true);
    if (!res) {
      return std::unexpected(project::Error("PKG0002", res.error()));
    }
    out.program = std::move(*res);
    out.phases.push_back(
        {"execution", ElapsedMilliseconds(phase_start), std::nullopt});
    // H1.6 (D85): a panic trace in stderr is symbolized against the exe just
    // run.
    if (out.program->err.find("crux-frame ") != std::string::npos) {
      std::string warning;
      out.program->err = SymbolizeLog(destination, out.program->err, warning);
      if (!warning.empty()) {
        out.program->err +=
            std::string(crux::tool_name) + ": warning: " + warning + "\n";
      }
    }
    out.exit_code = out.program->exit_code;
    return out.exit_code;
  }
  if (command == "fuzz") {
    // Slice 5e (D518): libFuzzer keeps its corpus in target/fuzz/<M.F>/corpus
    // and writes findings (crash-<sha1>) to target/fuzz/<M.F>/artifacts/; a
    // finding is a non-zero exit. The user's `-- args` follow ours (libFuzzer:
    // last flag wins).
    const auto base = root / "target" / "fuzz" / fuzz_directory;
    const auto inside = fs::path("target") / "fuzz" / fuzz_directory;
    if (const auto ok = crux::TryRequireNoLinks(root, inside, "fuzz directory");
        !ok) {
      return std::unexpected(project::Error("PKG0003", ok.error()));
    }
    std::error_code ec;
    fs::create_directories(base / "corpus", ec);
    if (ec) {
      return std::unexpected(
          project::Error("PKG0002", "cannot create fuzz corpus directory: " +
                                        ec.message()));
    }
    fs::create_directories(base / "artifacts", ec);
    if (ec) {
      return std::unexpected(project::Error(
          "PKG0002",
          "cannot create fuzz artifact directory: " + ec.message()));
    }
    if (const auto ok = crux::TryRequireNoLinks(root, inside / "corpus",
                                                "fuzz corpus directory");
        !ok) {
      return std::unexpected(project::Error("PKG0003", ok.error()));
    }
    if (const auto ok = crux::TryRequireNoLinks(root, inside / "artifacts",
                                                "fuzz artifact directory");
        !ok) {
      return std::unexpected(project::Error("PKG0003", ok.error()));
    }
    std::vector<std::string> run{
        destination.string(),
        "-artifact_prefix=" + ((base / "artifacts").string() + "/")};
    run.insert(run.end(), arguments.begin(), arguments.end());
    run.push_back((base / "corpus").string());
    const auto phase_start = std::chrono::steady_clock::now();
    if (json) {
      // The envelope carries the output; keep its tail (the final crash
      // report).
      auto res = crux::TryCaptureProcess(run, kProgramOutputLimit, true, 0,
                                         nullptr, nullptr, nullptr, nullptr,
                                         false, true);
      if (!res) {
        return std::unexpected(project::Error("PKG0002", res.error()));
      }
      out.program = std::move(*res);
      out.phases.push_back(
          {"execution", ElapsedMilliseconds(phase_start), std::nullopt});
      out.exit_code = out.program->exit_code;
      return out.exit_code;
    }
    // Text: the fuzzer inherits stdout / stderr, so its progress shows live and
    // Ctrl-C loses nothing. The build output prints first, then is not
    // re-emitted.
    Relay(std::cout, out.compiler->out);
    Relay(std::cerr, out.compiler->err);
    out.compiler.reset();
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
    InterruptGuard interrupt;
    int code = 1;
    // Wave R6: remove once callees switch to Try*
    try {
      code = crux::RunProcess(run);
    } catch (const std::exception& e) {
      return std::unexpected(project::Error("PKG0002", e.what()));
    }
    out.phases.push_back(
        {"execution", ElapsedMilliseconds(phase_start), std::nullopt});
    out.exit_code = code;
    return code;
  }
  out.exit_code = 0;
  return 0;
}
}  // namespace crux::cli
