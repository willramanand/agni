#include <chrono>
#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

#include "cli/CliHelp.hpp"
#include "cli/CommandRoute.hpp"
#include "cli/DaemonCommand.hpp"
#include "cli/ProjectRequest.hpp"
#include "cli/SymbolizeCommand.hpp"
#include "cli/TerminalMenu.hpp"
#include "diagnostic_index.hpp"
#include "driver/FileInvocation.hpp"
#include "ffi/bind_c/BindC.hpp"
#include "format/Formatter.hpp"
#include "integrations/veyl/ModelExport.hpp"
#include "lsp/LanguageServer.hpp"
#include "platform/ProcessTuning.hpp"
#include "stack.hpp"
#include "support/ToolName.hpp"

int main(int argc, char** argv) {
  if (const auto result = Agni::TryCliHelp(argc, argv)) {
    return *result;
  }
  const auto route = Agni::cli::RouteCommand(argc, argv);
  if (route == Agni::cli::CommandRoute::kFile) {
    return Agni::RunCompilerCli(argc, argv, Agni::Veyl::k_ModelExporter);
  }
    std::string selection;
    char* chosen[3]{};
    if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "ui")) {
      const auto result = Agni::Project::TerminalMenu();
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
    Agni::TuneProcess();
    // `agni fmt` parses in process: run every command on the frontend stack
    // (stack.hpp).
    return Agni::run_on_frontend_stack([&] {
      using Agni::cli::CommandRoute;
      switch (route) {
        case CommandRoute::kFormatter:
          return Agni::RunFormatter(argc - 1, argv + 1);
        case CommandRoute::kExplain:
          return Agni::run_explain(argc - 1, argv + 1);
        case CommandRoute::kLanguageServer:
          return Agni::lsp::RunLanguageServer(argc - 1, argv + 1);
        case CommandRoute::kBindC:
          return Agni::BindC::RunBindC(argc - 1, argv + 1);
        case CommandRoute::kFile:
          // Handled before opening the menu or starting a frontend thread.
          return 1;
        case CommandRoute::kSymbolize:
          return Agni::cli::RunSymbolizeCommand(argc, argv);
        case CommandRoute::kDaemon:
          return Agni::cli::RunDaemonCommand(argc, argv);
        case CommandRoute::kProject:
          return Agni::cli::RunProject(
              {{argv, static_cast<std::size_t>(argc)}, started});
      }
      return 1;
    });
}
