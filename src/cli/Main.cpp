#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

#include "cli/AndroidCommand.hpp"
#include "cli/AuditCommand.hpp"
#include "cli/CliHelp.hpp"
#include "cli/CommandRoute.hpp"
#include "cli/DaemonCommand.hpp"
#include "cli/DebugProbeCommand.hpp"
#include "cli/InspectCommand.hpp"
#include "cli/ProjectRequest.hpp"
#include "cli/SymbolizeCommand.hpp"
#include "cli/TerminalMenu.hpp"
#include "driver/FileInvocation.hpp"
#include "driver/IdentityRecord.hpp"
#include "ffi/bind_c/BindC.hpp"
#include "format/Formatter.hpp"
#include "integrations/veyl/ModelExport.hpp"
#include "lsp/LanguageServer.hpp"
#include "platform/ProcessTuning.hpp"
#include "query/ApiCommand.hpp"
#include "query/ContextCommand.hpp"
#include "query/ExamplesCommand.hpp"
#include "query/ExplainJson.hpp"
#include "query/GuideCommand.hpp"
#include "query/SearchCommand.hpp"
#include "Stack.hpp"
#include "support/ToolName.hpp"

auto main(int argc, char** argv) -> int
{
    if (const auto k_Result = Agni::TryCliHelp(argc, argv))
    {
        return *k_Result;
    }
    if (const auto k_AndroidNew = Agni::Cli::TryRunAndroidNewCommand(argc, argv))
    {
        return *k_AndroidNew;
    }
    const auto k_Route = Agni::Cli::RouteCommand(argc, argv);
    if (k_Route == Agni::Cli::CommandRoute::File)
    {
        return Agni::RunCompilerCli(argc, argv, Agni::Veyl::k_ModelExporter);
    }
    std::string selection;
    std::array<const char*, 3> chosen{};
    std::span<const char* const> projectArgs{argv, static_cast<std::size_t>(argc)};
    if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "ui"))
    {
        const auto k_Result = Agni::Project::TerminalMenu();
        if (!k_Result.m_Command)
        {
            return k_Result.m_Status;
        }
        selection = k_Result.m_Command;
        chosen[0] = argv[0];
        chosen[1] = selection.c_str();
        projectArgs = {chosen.data(), 2};
        // The menu offers only project actions, version and help.
    }
    const auto k_Started = std::chrono::steady_clock::now();
    Agni::TuneProcess();
    // `agni fmt` parses in process: run every command on the frontend stack
    // (stack.hpp).
    return Agni::RunOnFrontendStack(
        [&]
        {
            using Agni::Cli::CommandRoute;
            const Agni::Query::CommandContext k_QueryCtx{Agni::k_CompilerBuildId};
            switch (k_Route)
            {
            case CommandRoute::Formatter:
                return Agni::RunFormatter(argc - 1, argv + 1);
            case CommandRoute::Guide:
                return Agni::Query::RunGuide(argc - 1, argv + 1, k_QueryCtx);
            case CommandRoute::Examples:
                return Agni::Query::RunExamples(argc - 1, argv + 1, k_QueryCtx);
            case CommandRoute::Api:
                return Agni::Query::RunApi(argc - 1, argv + 1, k_QueryCtx);
            case CommandRoute::Search:
                return Agni::Query::RunSearch(argc - 1, argv + 1, k_QueryCtx);
            case CommandRoute::Context:
                return Agni::Query::RunContext(argc - 1, argv + 1, k_QueryCtx);
            case CommandRoute::Explain:
                return Agni::Query::RunExplainCommand(argc - 1, argv + 1, k_QueryCtx);
            case CommandRoute::LanguageServer:
                return Agni::Lsp::RunLanguageServer(argc - 1, argv + 1);
            case CommandRoute::BindC:
                return Agni::BindC::RunBindC(argc - 1, argv + 1);
            case CommandRoute::File:
                // Handled before opening the menu or starting a frontend thread.
                return 1;
            case CommandRoute::Symbolize:
                return Agni::Cli::RunSymbolizeCommand(argc, argv);
            case CommandRoute::Daemon:
                return Agni::Cli::RunDaemonCommand(argc, argv);
            case CommandRoute::Inspect:
                return Agni::Cli::RunInspectCommand(argc, argv);
            case CommandRoute::Audit:
                return Agni::Cli::RunAuditCommand(argc, argv);
            case CommandRoute::DebugProbe:
                return Agni::Cli::RunDebugProbeCommand(argc, argv);
            case CommandRoute::Android:
                return Agni::Cli::RunAndroidCommand(argc, argv);
            case CommandRoute::Project:
                return Agni::Cli::RunProject({projectArgs, k_Started});
            }
            return 1;
        });
}
