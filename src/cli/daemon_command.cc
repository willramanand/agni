#include "cli/daemon_command.h"

#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "cli/relay.h"
#include "compiler_identity.hpp"
#include "daemon.hpp"
#include "driver/identity_record.h"
#include "platform/environment.h"
#include "platform/subprocess.h"
#include "support/count/ParseCount.hpp"
#include "support/tool_name.h"

namespace crux::cli {
int RunDaemonCommand(int argc, const char* const* argv) {
  const std::string sub = argc >= 3 ? std::string(argv[2]) : std::string();
  if (sub != "status" && sub != "stop" && sub != "start") {
    std::cerr
        << "usage: " << crux::tool_name
        << " daemon start [--idle-timeout=N] [--max-rss-mib=M] | status "
           "[--format json] | stop\n";
    return 1;
  }
  std::filesystem::path compiler;
  bool sibling = false;
  // Wave R6: remove once ExecutablePath/compiler_has_identity switch to Try*
  try {
    compiler = crux::ExecutablePath();
    sibling = compiler_has_identity(compiler, crux::kCompilerBuildId);
  } catch (const std::exception& error) {
    std::cerr << crux::tool_name << ": error: " << error.what() << '\n';
    return 1;
  }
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
      // Wave R6: remove once daemon helpers switch to Try*
      try {
        const auto workers =
            crux::daemon_query_all_status(crux::kCompilerBuildId, compiler);
        if (json) {
          std::cout << crux::format_daemon_status_json(
              workers, crux::kCompilerBuildId,
              crux::daemon_endpoint_address(crux::kCompilerBuildId, compiler));
        } else {
          std::cout << crux::format_daemon_status_human(workers);
        }
        return workers.empty() ? 1 : 0;
      } catch (const std::exception& error) {
        std::cerr << crux::tool_name << ": error: " << error.what() << '\n';
        return 1;
      }
    }
    std::vector<std::string> cmd{compiler.string(), "--daemon-status"};
    for (int i = 3; i < argc; ++i) {
      cmd.emplace_back(argv[i]);
    }
    const auto res = crux::TryCaptureProcess(cmd);
    if (!res) {
      std::cerr << crux::tool_name << ": error: " << res.error() << '\n';
      return 1;
    }
    Relay(std::cout, res->out);
    Relay(std::cerr, res->err);
    return res->exit_code;
  }
  if (sub == "stop") {
    if (sibling) {
      std::uint32_t stopped = 0;
      // Wave R6: remove once daemon helpers switch to Try*
      try {
        stopped =
            crux::daemon_request_stop_all(crux::kCompilerBuildId, compiler);
      } catch (const std::exception& error) {
        std::cerr << crux::tool_name << ": error: " << error.what() << '\n';
        return 1;
      }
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
        crux::TryCaptureProcess({compiler.string(), "--daemon-stop"});
    if (!res) {
      std::cerr << crux::tool_name << ": error: " << res.error() << '\n';
      return 1;
    }
    Relay(std::cout, res->out);
    Relay(std::cerr, res->err);
    return res->exit_code;
  }
  // `agni daemon start [--idle-timeout=N] [--max-rss-mib=M]`
  std::optional<std::uint64_t> idle_secs;
  std::optional<std::uint64_t> max_rss_mib;
  for (int i = 3; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg.starts_with("--idle-timeout=")) {
      idle_secs = Agni::ParseCount(arg.substr(15));
      if (!idle_secs) {
        std::cerr << crux::tool_name
                  << ": error: --idle-timeout takes a positive integer\n";
        return 1;
      }
    } else if (arg.starts_with("--max-rss-mib=")) {
      max_rss_mib = Agni::ParseCount(arg.substr(14));
      if (!max_rss_mib) {
        std::cerr << crux::tool_name
                  << ": error: --max-rss-mib takes a positive integer\n";
        return 1;
      }
    } else {
      std::cerr << crux::tool_name
                << ": error: unknown daemon start option: " << arg << '\n';
      return 1;
    }
  }
  if (sibling) {
    // Wave R6: remove once daemon helpers switch to Try*
    try {
      if (!crux::daemon_start_detached(compiler, crux::kCompilerBuildId,
                                       idle_secs, max_rss_mib, 0)) {
        std::cerr << crux::tool_name
                  << ": error: compiler daemon did not become ready in time\n";
        return 1;
      }
      const auto workers =
          crux::daemon_query_all_status(crux::kCompilerBuildId, compiler);
      std::cout << crux::format_daemon_status_human(workers);
      return 0;
    } catch (const std::exception& error) {
      std::cerr << crux::tool_name << ": error: " << error.what() << '\n';
      return 1;
    }
  }
  // Unverified pair: use the selected compiler's own management CLI.
  auto check_running = [&]() {
    return crux::TryCaptureProcess({compiler.string(), "--daemon-status"});
  };
  if (auto st = check_running(); st && st->exit_code == 0) {
    Relay(std::cout, st->out);
    return 0;
  }
  bool spawned = false;
  // Wave R6: remove once daemon helpers switch to Try*
  try {
    spawned = crux::daemon_spawn_server_process(compiler, idle_secs,
                                                max_rss_mib, 0);
  } catch (const std::exception& error) {
    std::cerr << crux::tool_name << ": error: " << error.what() << '\n';
    return 1;
  }
  if (!spawned) {
    std::cerr << crux::tool_name
              << ": error: failed to start compiler daemon\n";
    return 1;
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
  while (std::chrono::steady_clock::now() < deadline) {
    if (auto st = check_running(); st && st->exit_code == 0) {
      Relay(std::cout, st->out);
      return 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  std::cerr << crux::tool_name
            << ": error: compiler daemon did not become ready in time\n";
  return 1;
}
}  // namespace crux::cli
