#include "driver/FileInvocation.hpp"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "Daemon.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/DaemonRequest.hpp"
#include "driver/DiagnosticFixes.hpp"
#include "driver/FileAttempt.hpp"
#include "driver/FileExport.hpp"
#include "driver/IdentityRecord.hpp"
#include "driver/SummaryRetry.hpp"
#include "platform/Environment.hpp"
#include "platform/ProcessTuning.hpp"
#include "Stack.hpp"
#include "support/ToolName.hpp"
#include "VerifyIncremental.hpp"

namespace Agni
{
namespace
{
auto ReportDaemonStatus(int argc, char* const* argv) -> int
{
    bool json = false;
    for (int i = 2; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if ((k_Arg == "--format" && i + 1 < argc && std::string_view(argv[i + 1]) == "json") || k_Arg == "--json")
        {
            json = true;
        }
    }
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        std::cerr << Agni::k_ToolName << ": fatal error: " << k_Exe.error() << '\n';
        return 1;
    }
    const auto k_Workers = DaemonQueryAllStatus(Agni::k_CompilerBuildId, *k_Exe);
    if (json)
    {
        std::cout << FormatDaemonStatusJson(k_Workers, Agni::k_CompilerBuildId,
                                            DaemonEndpointAddress(Agni::k_CompilerBuildId, *k_Exe));
    }
    else
    {
        std::cout << FormatDaemonStatusHuman(k_Workers);
    }
    return k_Workers.empty() ? 1 : 0;
}

auto StopDaemon() -> int
{
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        std::cerr << Agni::k_ToolName << ": fatal error: " << k_Exe.error() << '\n';
        return 1;
    }
    const uint32_t k_Stopped = DaemonRequestStopAll(Agni::k_CompilerBuildId, *k_Exe);
    if (k_Stopped == 0)
    {
        std::cout << "Daemon not running\n";
    }
    else if (k_Stopped == 1)
    {
        std::cout << "Daemon stopped\n";
    }
    else
    {
        std::cout << "Daemon stopped (" << k_Stopped << " workers)\n";
    }
    return 0;
}

} // namespace

auto RunCompilerCli(int argc, char** argv, const FileExporter& exporter) -> int
{
    ClearThreadBail();
    InitDiagnosticFixesHook();
    Agni::TuneProcess();
    if (argc >= 2)
    {
        const std::string_view k_Cmd(argv[1]);
        if (k_Cmd == "--daemon-serve")
        {
            return RunDaemonServer(argc, argv, exporter);
        }
        if (k_Cmd == "--daemon-status")
        {
            return ReportDaemonStatus(argc, argv);
        }
        if (k_Cmd == "--daemon-stop")
        {
            return StopDaemon();
        }
    }
    // Determine whether this invocation should transparently use the resident
    // daemon.
    std::optional<bool> cliDaemon;
    bool includeFixes = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg == "--daemon")
        {
            cliDaemon = true;
        }
        else if (k_Arg == "--no-daemon")
        {
            cliDaemon = false;
        }
        else if (k_Arg == "--include-fixes")
        {
            includeFixes = true;
        }
    }
    const bool k_UseDaemon = !includeFixes && cliDaemon.value_or(Agni::DaemonEnvEnabled().value_or(false)) &&
                             !Agni::DaemonShouldBypass(argc, argv);
    if (k_UseDaemon)
    {
        auto req = Agni::BuildDaemonCompileReq(argc, argv);
        Agni::DaemonCompileResp resp;
        const auto k_Exe = Agni::TryExecutablePath();
        if (k_Exe && Agni::DaemonTryCompile(Agni::k_CompilerBuildId, *k_Exe, std::move(req), resp, true))
        {
            if (!resp.m_StdoutBytes.empty())
            {
                std::cout.write(resp.m_StdoutBytes.data(), static_cast<std::streamsize>(resp.m_StdoutBytes.size()));
                std::cout.flush();
            }
            if (!resp.m_StderrBytes.empty())
            {
                std::cerr.write(resp.m_StderrBytes.data(), static_cast<std::streamsize>(resp.m_StderrBytes.size()));
                std::cerr.flush();
            }
            return resp.m_ExitCode;
        }
        // Seamless fallback to direct in-process execution on connect/IPC failure
        // or timeout.
    }

    // P2 b8: `build --verify-incremental` (or AGNI_NO_INCREMENTAL=1) runs
    // this build and a clean shadow of it as child processes and compares them
    // (verify_incremental.hpp).
    if (auto verified = VerifyIncrementalArguments(argc, argv))
    {
        return VerifyIncremental(*verified);
    }
    // The whole invocation, destructors included, runs on the frontend stack
    // (stack.hpp). P2 b4: a stale module summary throws before anything is
    // published; the build then reruns once with summaries recorded but not
    // read.
    return Agni::RunOnFrontendStack(
        [&]
        {
            struct IncludeFixesScope
            {
                bool m_Prev;
                explicit IncludeFixesScope(bool enabled) : m_Prev(IncludeFixesEnabled())
                {
                    SetIncludeFixesEnabled(enabled);
                }
                IncludeFixesScope(const IncludeFixesScope&) = delete;
                auto operator=(const IncludeFixesScope&) -> IncludeFixesScope& = delete;
                ~IncludeFixesScope()
                {
                    SetIncludeFixesEnabled(m_Prev);
                }
            } const k_FixesScope(includeFixes);
            const auto k_Outcome = RunWithSummaryRetry(
                [&](FileAttempt attempt) -> FileAttemptOutcome
                {
                    bool stale = false;
                    const int k_Code = RunFileAttempt(argc, argv, exporter, attempt, &stale);
                    return {k_Code, stale};
                },
                []
                {
                });
            if (k_Outcome.m_SummaryStale)
            {
                const std::string_view k_Brand = Agni::k_ToolName;
                std::fprintf(stderr, "%.*s: fatal error: stale module summary\n", static_cast<int>(k_Brand.size()),
                             k_Brand.empty() ? "" : k_Brand.data());
                return 1;
            }
            return k_Outcome.m_ExitCode;
        });
}
} // namespace Agni
