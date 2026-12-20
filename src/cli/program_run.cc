#include "cli/program_run.h"

#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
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
#include "platform/files.h"
#include "platform/subprocess.h"
#include "cli/symbolize_support.h"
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

int ProgramRun::Execute(CompileResult& out) const {
  if (command == "run" || command == "test") {
    const auto phase_start = std::chrono::steady_clock::now();
    std::vector<std::string> run{destination.string()};
    run.insert(run.end(), arguments.begin(), arguments.end());
    out.program =
        crux::CaptureProcess(run, kProgramOutputLimit, false, 0, nullptr,
                             nullptr, nullptr, nullptr, false, true);
    out.phases.push_back(
        {"execution", ElapsedMilliseconds(phase_start), std::nullopt});
    // H1.6 (D85): a panic trace in stderr is symbolized against the exe just
    // run.
    if (out.program->err.find("crux-frame ") != std::string::npos) {
      std::string warning;
      try {
        out.program->err =
            symbolize_log(destination, out.program->err, warning);
      } catch (const std::exception& error) {
        warning = error.what();
      }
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
    crux::RequireNoLinks(root, inside, "fuzz directory");
    fs::create_directories(base / "corpus");
    fs::create_directories(base / "artifacts");
    crux::RequireNoLinks(root, inside / "corpus", "fuzz corpus directory");
    crux::RequireNoLinks(root, inside / "artifacts", "fuzz artifact directory");
    std::vector<std::string> run{
        destination.string(),
        "-artifact_prefix=" + ((base / "artifacts").string() + "/")};
    run.insert(run.end(), arguments.begin(), arguments.end());
    run.push_back((base / "corpus").string());
    const auto phase_start = std::chrono::steady_clock::now();
    if (json) {
      // The envelope carries the output; keep its tail (the final crash
      // report).
      out.program =
          crux::CaptureProcess(run, kProgramOutputLimit, true, 0, nullptr,
                               nullptr, nullptr, nullptr, false, true);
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
    const int code = crux::RunProcess(run);
    out.phases.push_back(
        {"execution", ElapsedMilliseconds(phase_start), std::nullopt});
    out.exit_code = code;
    return code;
  }
  out.exit_code = 0;
  return 0;
}
}  // namespace crux::cli
