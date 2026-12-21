#include "cli/CompilerTransport.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <expected>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cli/ProjectReport.hpp"
#include "compiler_identity.hpp"
#include "daemon.hpp"
#include "driver/IdentityRecord.hpp"
#include "noop.hpp"
#include "platform/Subprocess.hpp"
#include "progress.hpp"
#include "support/ToolName.hpp"

namespace Agni::cli {
std::expected<void, Project::Error> CompilerTransport::Execute(
    CompilerCommand request, CompileResult& out) const {
  auto& command = request.arguments;
  // Re-read per invocation. A project can run multiple builds, and
  // even a replacement with identical metadata invalidates both shortcuts.
  const bool compiler_matches_toolchain =
      Agni::compiler_has_identity(compiler, Agni::kCompilerBuildId);
  if (!compiler_matches_toolchain) {
    command.push_back("--no-daemon");
    request.noop_missed = false;
    request.noop_explain.clear();
  } else if (daemon_flag) {
    command.push_back(*daemon_flag ? "--daemon" : "--no-daemon");
  }
  if (!request.checking) {
    command.insert(command.end(), {"-o", request.destination.string()});
  }
  const auto phase_start = std::chrono::steady_clock::now();
  // P2 a0: the timings report's clock starts at this driver's start; the
  // compiler records the driver's work so far as stage `driver` (the spawn
  // lands in untimed_ms).
  std::vector<std::pair<std::string, std::string>> origin;
  if (request.timings) {
    origin.emplace_back("AGNI_INTERNAL_TIMINGS_ORIGIN",
                        Agni::Timings::driver_origin(started));
  }
  // P2 b1: the no-op check above ran to a miss on these inputs; the compiler
  // skips its own copy of it (a wrong hint only costs a rebuild, never a stale
  // hit).
  if (request.noop_missed) {
    origin.emplace_back("AGNI_INTERNAL_NOOP_CHECKED", "miss");
  }
  if (request.suppress_tty_progress) {
    origin.emplace_back("AGNI_PROGRESS", "never");
    origin.emplace_back("AGNI_INTERNAL_PROGRESS_CONSOLE", "");
  } else {
    origin.insert(origin.end(), progress_environment.begin(),
                  progress_environment.end());
  }
  origin.insert(origin.end(), diag_environment.begin(), diag_environment.end());
  std::optional<Agni::progress::Hold> compiler_draws;
  if (!request.suppress_tty_progress) {
    compiler_draws.emplace();  // the compiler owns the progress line meanwhile
  }
  if (verbose) {
    const std::lock_guard<std::mutex> lock(verbose_mu);
    const Agni::progress::Hold quiet_progress;
    std::cerr << '[' << Agni::k_ToolName << "] running:";
    for (const auto& part : command) {
      std::cerr << ' ' << part;
    }
    std::cerr << '\n';
  }
  // Phase 6B: the project driver can send requests directly to the daemon.
  const bool want_daemon =
      daemon_flag.value_or(Agni::daemon_env_enabled().value_or(false));
  const bool try_direct_daemon = want_daemon && compiler_matches_toolchain &&
                                 !Agni::daemon_should_bypass(command);
  bool used_direct_daemon = false;
  if (try_direct_daemon) {
    std::vector<std::pair<std::string, std::string>> daemon_env = origin;
    if (!request.suppress_tty_progress &&
        Agni::progress::mode() == Agni::progress::Mode::tty) {
      // A detached daemon has no attached console; suppress TTY progress lines
      // rather than letting `\r` updates land in captured stderr.
      for (auto& [k, v] : daemon_env) {
        if (k == "AGNI_PROGRESS") {
          v = "never";
        } else if (k == "AGNI_INTERNAL_PROGRESS_CONSOLE") {
          v.clear();
        }
      }
    }
    auto req = Agni::build_daemon_compile_req(command, daemon_env, true);
    Agni::DaemonCompileResp resp;
    if (Agni::daemon_try_compile(Agni::kCompilerBuildId, compiler,
                                 std::move(req), resp, true,
                                 request.daemon_pool_slot)) {
      out.compiler =
          Agni::ProcessOutput{resp.exit_code, std::move(resp.stdout_bytes),
                              std::move(resp.stderr_bytes), false};
      used_direct_daemon = true;
    }
  }
  if (!used_direct_daemon) {
    std::vector<std::string> fallback_command = command;
    if (try_direct_daemon) {
      // Direct IPC failed or timed out. Disable the daemon for the child
      // process.
      fallback_command.erase(std::remove(fallback_command.begin() + 1,
                                         fallback_command.end(), "--daemon"),
                             fallback_command.end());
      fallback_command.push_back("--no-daemon");
    }
    const std::vector<std::string> drop_hint{"AGNI_INTERNAL_NOOP_CHECKED"};
    auto captured = Agni::TryCaptureProcess(
        fallback_command, SIZE_MAX, false, 0, nullptr,
        compiler_matches_toolchain ? nullptr : &drop_hint, &origin);
    if (!captured) {
      return std::unexpected(Project::Error("PKG0002", captured.error()));
    }
    out.compiler = std::move(*captured);
  }
  if (explain_cache && !request.noop_explain.empty()) {
#ifdef _WIN32
    std::string translated;
    for (char c : request.noop_explain) {
      if (c == '\n') {
        translated += '\r';
      }
      translated += c;
    }
    out.compiler->m_Err = translated + out.compiler->m_Err;
#else
    out.compiler->m_Err = request.noop_explain + out.compiler->m_Err;
#endif
  }
  out.phases.push_back(
      {request.checking ? "compiler_check" : "compiler_build_and_link",
       ElapsedMilliseconds(phase_start), std::nullopt});
  return {};
}
}  // namespace Agni::cli
