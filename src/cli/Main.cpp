#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#include <shellapi.h>
#endif

#include "cli/AuditCommand.hpp"
#include "cli/CliHelp.hpp"
#include "cli/CommandRoute.hpp"
#include "cli/DaemonCommand.hpp"
#include "cli/DebugProbeCommand.hpp"
#include "cli/InspectCommand.hpp"
#include "cli/ProjectRequest.hpp"
#include "cli/SymbolizeCommand.hpp"
#include "cli/TargetDoctor.hpp"
#include "cli/TerminalMenu.hpp"
#include "config.hpp"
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
#ifdef _WIN32
    // Preserve non-ASCII paths and arguments losslessly as UTF-8 on Windows
    // regardless of the host ANSI codepage.
    std::vector<std::string> utf8Storage;
    std::vector<char*> utf8Ptrs;
    int wargc = 0;
    if (LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc); wargv != nullptr && wargc > 0)
    {
        utf8Storage.reserve(static_cast<std::size_t>(wargc));
        utf8Ptrs.reserve(static_cast<std::size_t>(wargc) + 1U);
        for (int i = 0; i < wargc; ++i)
        {
            const int k_Len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
            if (k_Len > 1)
            {
                std::string s(static_cast<std::size_t>(k_Len - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), k_Len, nullptr, nullptr);
                utf8Storage.push_back(std::move(s));
            }
            else
            {
                utf8Storage.emplace_back();
            }
        }
        LocalFree(static_cast<HLOCAL>(wargv));
        for (auto& s : utf8Storage)
        {
            utf8Ptrs.push_back(s.data());
        }
        utf8Ptrs.push_back(nullptr);
        argc = wargc;
        argv = utf8Ptrs.data();
    }
#endif
    if (const auto k_Result = Agni::TryCliHelp(argc, argv))
    {
        return *k_Result;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--version")
    {
        std::puts("agni " AGNI_COMPILER_VERSION);
        return 0;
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
            case CommandRoute::Doctor:
                return Agni::Cli::RunDoctorCommand({argv, static_cast<std::size_t>(argc)});
            case CommandRoute::Project:
                return Agni::Cli::RunProject({projectArgs, k_Started});
            }
            return 1;
        });
}
