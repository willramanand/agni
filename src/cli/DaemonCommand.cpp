#include "cli/DaemonCommand.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "cli/Relay.hpp"
#include "compiler_identity.hpp"
#include "daemon.hpp"
#include "driver/IdentityRecord.hpp"
#include "platform/Environment.hpp"
#include "platform/Subprocess.hpp"
#include "support/count/ParseCount.hpp"
#include "support/ToolName.hpp"

namespace Agni::cli {
int RunDaemonCommand(int argc, const char* const* argv) {
  const std::string sub = argc >= 3 ? std::string(argv[2]) : std::string();
  if (sub != "status" && sub != "stop" && sub != "start") {
    std::cerr
        << "usage: " << Agni::k_ToolName
        << " daemon start [--idle-timeout=N] [--max-rss-mib=M] | status "
           "[--format json] | stop\n";
    return 1;
  }
  const auto compiler_res = Agni::TryExecutablePath();
  if (!compiler_res) {
    std::cerr << Agni::k_ToolName << ": error: " << compiler_res.error() << '\n';
    return 1;
  }
  const std::filesystem::path& compiler = *compiler_res;
  const bool sibling = compiler_has_identity(compiler, Agni::kCompilerBuildId);
  if (sub == "status") {
    bool json = false;
    for (int i = 3; i < argc; ++i) {
      const std::string_view arg(argv[i]);
      if ((arg == "--format" && i + 1 < argc &&
           std::string_view(argv[i + 1]) == "json") ||
          arg == "--json") {
        json = true;
      }
    }
    if (sibling) {
      const auto workers =
          Agni::daemon_query_all_status(Agni::kCompilerBuildId, compiler);
      if (json) {
        std::cout << Agni::format_daemon_status_json(
            workers, Agni::kCompilerBuildId,
            Agni::daemon_endpoint_address(Agni::kCompilerBuildId, compiler));
      } else {
        std::cout << Agni::format_daemon_status_human(workers);
      }
      return workers.empty() ? 1 : 0;
    }
    std::vector<std::string> cmd{compiler.string(), "--daemon-status"};
    for (int i = 3; i < argc; ++i) {
      cmd.emplace_back(argv[i]);
    }
    const auto res = Agni::TryCaptureProcess(cmd);
    if (!res) {
      std::cerr << Agni::k_ToolName << ": error: " << res.error() << '\n';
      return 1;
    }
    Relay(std::cout, res->m_Out);
    Relay(std::cerr, res->m_Err);
    return res->m_ExitCode;
  }
  if (sub == "stop") {
    if (sibling) {
      const std::uint32_t stopped =
          Agni::daemon_request_stop_all(Agni::kCompilerBuildId, compiler);
      if (stopped == 0) {
        std::cout << "Daemon not running\n";
      } else if (stopped == 1) {
        std::cout << "Daemon stopped\n";
      } else {
        std::cout << "Daemon stopped (" << stopped << " workers)\n";
      }
      return 0;
    }
    const auto res =
        Agni::TryCaptureProcess({compiler.string(), "--daemon-stop"});
    if (!res) {
      std::cerr << Agni::k_ToolName << ": error: " << res.error() << '\n';
      return 1;
    }
    Relay(std::cout, res->m_Out);
    Relay(std::cerr, res->m_Err);
    return res->m_ExitCode;
  }
  // `agni daemon start [--idle-timeout=N] [--max-rss-mib=M]`
  std::optional<std::uint64_t> idle_secs;
  std::optional<std::uint64_t> max_rss_mib;
  for (int i = 3; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg.starts_with("--idle-timeout=")) {
      idle_secs = Agni::ParseCount(arg.substr(15));
      if (!idle_secs) {
        std::cerr << Agni::k_ToolName
                  << ": error: --idle-timeout takes a positive integer\n";
        return 1;
      }
    } else if (arg.starts_with("--max-rss-mib=")) {
      max_rss_mib = Agni::ParseCount(arg.substr(14));
      if (!max_rss_mib) {
        std::cerr << Agni::k_ToolName
                  << ": error: --max-rss-mib takes a positive integer\n";
        return 1;
      }
    } else {
      std::cerr << Agni::k_ToolName
                << ": error: unknown daemon start option: " << arg << '\n';
      return 1;
    }
  }
  if (sibling) {
    if (!Agni::daemon_start_detached(compiler, Agni::kCompilerBuildId,
                                     idle_secs, max_rss_mib, 0)) {
      std::cerr << Agni::k_ToolName
                << ": error: compiler daemon did not become ready in time\n";
      return 1;
    }
    const auto workers =
        Agni::daemon_query_all_status(Agni::kCompilerBuildId, compiler);
    std::cout << Agni::format_daemon_status_human(workers);
    return 0;
  }
  // Unverified pair: use the selected compiler's own management CLI.
  auto check_running = [&]() {
    return Agni::TryCaptureProcess({compiler.string(), "--daemon-status"});
  };
  if (auto st = check_running(); st && st->m_ExitCode == 0) {
    Relay(std::cout, st->m_Out);
    return 0;
  }
  const bool spawned = Agni::daemon_spawn_server_process(compiler, idle_secs,
                                                       max_rss_mib, 0);
  if (!spawned) {
    std::cerr << Agni::k_ToolName
              << ": error: failed to start compiler daemon\n";
    return 1;
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
  while (std::chrono::steady_clock::now() < deadline) {
    if (auto st = check_running(); st && st->m_ExitCode == 0) {
      Relay(std::cout, st->m_Out);
      return 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  std::cerr << Agni::k_ToolName
            << ": error: compiler daemon did not become ready in time\n";
  return 1;
}
}  // namespace Agni::cli
