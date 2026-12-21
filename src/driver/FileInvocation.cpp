#include "driver/FileInvocation.hpp"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "daemon.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/DaemonRequest.hpp"
#include "driver/FileAttempt.hpp"
#include "driver/FileExport.hpp"
#include "driver/IdentityRecord.hpp"
#include "driver/SummaryRetry.hpp"
#include "platform/Environment.hpp"
#include "platform/ProcessTuning.hpp"
#include "stack.hpp"
#include "support/ToolName.hpp"
#include "verify_incremental.hpp"

namespace Agni {
namespace {
int ReportDaemonStatus(int argc, char** argv) {
  bool json = false;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if ((arg == "--format" && i + 1 < argc &&
         std::string_view(argv[i + 1]) == "json") ||
        arg == "--json") {
      json = true;
    }
  }
  const auto exe = TryExecutablePath();
  if (!exe) {
    std::cerr << Agni::k_ToolName << ": fatal error: " << exe.error() << '\n';
    return 1;
  }
  const auto workers = daemon_query_all_status(Agni::kCompilerBuildId, *exe);
  if (json) {
    std::cout << format_daemon_status_json(
        workers, Agni::kCompilerBuildId,
        daemon_endpoint_address(Agni::kCompilerBuildId, *exe));
  } else {
    std::cout << format_daemon_status_human(workers);
  }
  return workers.empty() ? 1 : 0;
}

int StopDaemon() {
  const auto exe = TryExecutablePath();
  if (!exe) {
    std::cerr << Agni::k_ToolName << ": fatal error: " << exe.error() << '\n';
    return 1;
  }
  const uint32_t stopped =
      daemon_request_stop_all(Agni::kCompilerBuildId, *exe);
  if (stopped == 0) {
    std::cout << "Daemon not running\n";
  } else if (stopped == 1) {
    std::cout << "Daemon stopped\n";
  } else {
    std::cout << "Daemon stopped (" << stopped << " workers)\n";
  }
  return 0;
}

}  // namespace

int RunCompilerCli(int argc, char** argv, const FileExporter& exporter) {
  ClearThreadBail();
    Agni::TuneProcess();
    if (argc >= 2) {
      const std::string_view cmd(argv[1]);
      if (cmd == "--daemon-serve") {
        return RunDaemonServer(argc, argv, exporter);
      }
      if (cmd == "--daemon-status") {
        return ReportDaemonStatus(argc, argv);
      }
      if (cmd == "--daemon-stop") {
        return StopDaemon();
      }
    }
    // Determine whether this invocation should transparently use the resident
    // daemon.
    std::optional<bool> cli_daemon;
    for (int i = 1; i < argc; ++i) {
      const std::string_view arg(argv[i]);
      if (arg == "--daemon") {
        cli_daemon = true;
      } else if (arg == "--no-daemon") {
        cli_daemon = false;
      }
    }
    const bool use_daemon =
        cli_daemon.value_or(Agni::daemon_env_enabled().value_or(false)) &&
        !Agni::daemon_should_bypass(argc, argv);
    if (use_daemon) {
      auto req = Agni::build_daemon_compile_req(argc, argv);
      Agni::DaemonCompileResp resp;
      const auto exe = Agni::TryExecutablePath();
      if (exe && Agni::daemon_try_compile(Agni::kCompilerBuildId, *exe,
                                          std::move(req), resp, true)) {
        if (!resp.stdout_bytes.empty()) {
          std::cout.write(
              resp.stdout_bytes.data(),
              static_cast<std::streamsize>(resp.stdout_bytes.size()));
          std::cout.flush();
        }
        if (!resp.stderr_bytes.empty()) {
          std::cerr.write(
              resp.stderr_bytes.data(),
              static_cast<std::streamsize>(resp.stderr_bytes.size()));
          std::cerr.flush();
        }
        return resp.exit_code;
      }
      // Seamless fallback to direct in-process execution on connect/IPC failure
      // or timeout.
    }

    // P2 b8: `build --verify-incremental` (or AGNI_VERIFY_INCREMENTAL=1) runs
    // this build and a clean shadow of it as child processes and compares them
    // (verify_incremental.hpp).
    if (auto verified = verify_incremental_arguments(argc, argv)) {
      return verify_incremental(*verified);
    }
    // The whole invocation, destructors included, runs on the frontend stack
    // (stack.hpp). P2 b4: a stale module summary throws before anything is
    // published; the build then reruns once with summaries recorded but not
    // read.
    return Agni::run_on_frontend_stack([&] {
      const auto outcome = RunWithSummaryRetry(
          [&](FileAttempt attempt) -> FileAttemptOutcome {
            bool stale = false;
            const int code =
                RunFileAttempt(argc, argv, exporter, attempt, &stale);
            return {code, stale};
          },
          [] {});
      if (outcome.summary_stale) {
        const std::string_view brand = Agni::k_ToolName;
        std::fprintf(stderr, "%.*s: fatal error: stale module summary\n",
                     static_cast<int>(brand.size()),
                     brand.empty() ? "" : brand.data());
        return 1;
      }
      return outcome.exit_code;
    });
}
}  // namespace Agni
