#include <chrono>
#include <cstddef>
#include <cstdio>
#if defined(__cpp_exceptions)
#include <exception>
#endif
#include <string>
#include <string_view>

#include "cli/cli_help.h"
#include "cli/command_route.h"
#include "cli/daemon_command.h"
#include "cli/project_request.h"
#include "cli/symbolize_command.h"
#include "cli/terminal_menu.h"
#include "diagnostic_index.hpp"
#include "driver/file_invocation.h"
#include "ffi/bind_c/bind_c.h"
#include "format/formatter.h"
#include "integrations/veyl/model_export.h"
#include "lsp/language_server.h"
#include "platform/process_tuning.h"
#include "stack.hpp"
#include "support/tool_name.h"

int main(int argc, char** argv) {
  if (const auto result = crux::TryCliHelp(argc, argv)) {
    return *result;
  }
  const auto route = crux::cli::RouteCommand(argc, argv);
  if (route == crux::cli::CommandRoute::kFile) {
    return crux::RunCompilerCli(argc, argv, crux::veyl::kModelExporter);
  }
#if defined(__cpp_exceptions)
  // Wave R6g-final: auto-eliminated under -fno-exceptions
  try {
#endif
    std::string selection;
    char* chosen[3]{};
    if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "ui")) {
      const auto result = crux::project::TerminalMenu();
      if (!result.command) {
        return result.status;
      }
      selection = result.command;
      chosen[0] = argv[0];
      chosen[1] = selection.data();
      argc = 2;
      argv = chosen;
      // The menu offers only project actions, version and help.
    }
    const auto started = std::chrono::steady_clock::now();
    crux::TuneProcess();
    // `agni fmt` parses in process: run every command on the frontend stack
    // (stack.hpp).
    return crux::run_on_frontend_stack([&] {
      using crux::cli::CommandRoute;
      switch (route) {
        case CommandRoute::kFormatter:
          return crux::RunFormatter(argc - 1, argv + 1);
        case CommandRoute::kExplain:
          return crux::run_explain(argc - 1, argv + 1);
        case CommandRoute::kLanguageServer:
          return crux::lsp::RunLanguageServer(argc - 1, argv + 1);
        case CommandRoute::kBindC:
          return crux::bind_c::RunBindC(argc - 1, argv + 1);
        case CommandRoute::kFile:
          // Handled before opening the menu or starting a frontend thread.
          return 1;
        case CommandRoute::kSymbolize:
          return crux::cli::RunSymbolizeCommand(argc, argv);
        case CommandRoute::kDaemon:
          return crux::cli::RunDaemonCommand(argc, argv);
        case CommandRoute::kProject:
          return crux::cli::RunProject(
              {{argv, static_cast<std::size_t>(argc)}, started});
      }
      return 1;
    });
#if defined(__cpp_exceptions)
  } catch (const std::exception& error) {
    const std::string_view brand = crux::tool_name;
    std::fprintf(stderr, "%.*s: fatal error: %s\n",
                 static_cast<int>(brand.size()),
                 brand.empty() ? "" : brand.data(), error.what());
  } catch (...) {
    const std::string_view brand = crux::tool_name;
    std::fprintf(stderr, "%.*s: unknown fatal error\n",
                 static_cast<int>(brand.size()),
                 brand.empty() ? "" : brand.data());
  }
  return 1;
#endif
}
