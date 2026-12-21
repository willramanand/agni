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
    const auto k_Workers = daemon_query_all_status(Agni::k_CompilerBuildId, *k_Exe);
    if (json)
    {
        std::cout << format_daemon_status_json(k_Workers, Agni::k_CompilerBuildId,
                                               daemon_endpoint_address(Agni::k_CompilerBuildId, *k_Exe));
    }
    else
    {
        std::cout << format_daemon_status_human(k_Workers);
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
    const uint32_t k_Stopped = daemon_request_stop_all(Agni::k_CompilerBuildId, *k_Exe);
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
    }
    const bool k_UseDaemon =
        cliDaemon.value_or(Agni::daemon_env_enabled().value_or(false)) && !Agni::daemon_should_bypass(argc, argv);
    if (k_UseDaemon)
    {
        auto req = Agni::build_daemon_compile_req(argc, argv);
        Agni::DaemonCompileResp resp;
        const auto k_Exe = Agni::TryExecutablePath();
        if (k_Exe && Agni::daemon_try_compile(Agni::k_CompilerBuildId, *k_Exe, std::move(req), resp, true))
        {
            if (!resp.stdout_bytes.empty())
            {
                std::cout.write(resp.stdout_bytes.data(), static_cast<std::streamsize>(resp.stdout_bytes.size()));
                std::cout.flush();
            }
            if (!resp.stderr_bytes.empty())
            {
                std::cerr.write(resp.stderr_bytes.data(), static_cast<std::streamsize>(resp.stderr_bytes.size()));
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
    if (auto verified = verify_incremental_arguments(argc, argv))
    {
        return verify_incremental(*verified);
    }
    // The whole invocation, destructors included, runs on the frontend stack
    // (stack.hpp). P2 b4: a stale module summary throws before anything is
    // published; the build then reruns once with summaries recorded but not
    // read.
    return Agni::run_on_frontend_stack(
        [&]
        {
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
