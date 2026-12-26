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
#include "CompilerIdentity.hpp"
#include "Daemon.hpp"
#include "driver/IdentityRecord.hpp"
#include "Noop.hpp"
#include "platform/Subprocess.hpp"
#include "Progress.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
auto CompilerTransport::Execute(CompilerCommand request, CompileResult& out) const
    -> std::expected<void, Project::Error>
{
    auto& command = request.m_Arguments;
    // Re-read per invocation. A project can run multiple builds, and
    // even a replacement with identical metadata invalidates both shortcuts.
    const bool k_CompilerMatchesToolchain = Agni::CompilerHasIdentity(m_Compiler, Agni::k_CompilerBuildId);
    if (!k_CompilerMatchesToolchain)
    {
        command.emplace_back("--no-daemon");
        request.m_NoopMissed = false;
        request.m_CheckCacheMissed = false;
        request.m_NoopExplain.clear();
    }
    else if (m_DaemonFlag)
    {
        command.emplace_back(*m_DaemonFlag ? "--daemon" : "--no-daemon");
    }
    if (!request.m_Checking)
    {
        command.insert(command.end(), {"-o", request.m_Destination.string()});
    }
    const auto k_PhaseStart = std::chrono::steady_clock::now();
    // P2 a0: the timings report's clock starts at this driver's start; the
    // compiler records the driver's work so far as stage `driver` (the spawn
    // lands in untimed_ms).
    std::vector<std::pair<std::string, std::string>> origin;
    if (request.m_Timings)
    {
        origin.emplace_back("AGNI_INTERNAL_TIMINGS_ORIGIN", Agni::Timings::DriverOrigin(m_Started));
    }
    // P2 b1: the no-op check above ran to a miss on these inputs; the compiler
    // skips its own copy of it (a wrong hint only costs a rebuild, never a stale
    // hit).
    if (request.m_NoopMissed)
    {
        origin.emplace_back("AGNI_INTERNAL_NOOP_CHECKED", "miss");
    }
    if (request.m_CheckCacheMissed)
    {
        origin.emplace_back("AGNI_INTERNAL_CHECK_CACHE_CHECKED", "miss");
    }
    if (request.m_SuppressTtyProgress)
    {
        origin.emplace_back("AGNI_PROGRESS", "never");
        origin.emplace_back("AGNI_INTERNAL_PROGRESS_CONSOLE", "");
    }
    else
    {
        origin.insert(origin.end(), m_ProgressEnvironment.begin(), m_ProgressEnvironment.end());
    }
    origin.insert(origin.end(), m_DiagEnvironment.begin(), m_DiagEnvironment.end());
    std::optional<Agni::Progress::Hold> compilerDraws;
    if (!request.m_SuppressTtyProgress)
    {
        compilerDraws.emplace(); // the compiler owns the progress line meanwhile
    }
    if (m_Verbose)
    {
        const std::lock_guard<std::mutex> k_Lock(m_VerboseMu);
        const Agni::Progress::Hold k_QuietProgress;
        std::cerr << '[' << Agni::k_ToolName << "] running:";
        for (const auto& part : command)
        {
            std::cerr << ' ' << part;
        }
        std::cerr << '\n';
    }
    // Phase 6B: the project driver can send requests directly to the daemon.
    const bool k_WantDaemon = m_DaemonFlag.value_or(Agni::DaemonEnvEnabled().value_or(false));
    const bool k_TryDirectDaemon = k_WantDaemon && k_CompilerMatchesToolchain && !Agni::DaemonShouldBypass(command);
    bool usedDirectDaemon = false;
    if (k_TryDirectDaemon)
    {
        std::vector<std::pair<std::string, std::string>> daemonEnv = origin;
        if (!request.m_SuppressTtyProgress && Agni::Progress::CurrentMode() == Agni::Progress::Mode::Tty)
        {
            // A detached daemon has no attached console; suppress TTY progress lines
            // rather than letting `\r` updates land in captured stderr.
            for (auto& [k, v] : daemonEnv)
            {
                if (k == "AGNI_PROGRESS")
                {
                    v = "never";
                }
                else if (k == "AGNI_INTERNAL_PROGRESS_CONSOLE")
                {
                    v.clear();
                }
            }
        }
        auto req = Agni::BuildDaemonCompileReq(command, daemonEnv, true);
        Agni::DaemonCompileResp resp;
        if (Agni::DaemonTryCompile(Agni::k_CompilerBuildId, m_Compiler, std::move(req), resp, true,
                                   request.m_DaemonPoolSlot))
        {
            out.m_Compiler = Agni::ProcessOutput{resp.m_ExitCode, std::move(resp.m_StdoutBytes),
                                                 std::move(resp.m_StderrBytes), false};
            usedDirectDaemon = true;
        }
    }
    if (!usedDirectDaemon)
    {
        std::vector<std::string> fallbackCommand = command;
        if (k_TryDirectDaemon)
        {
            // Direct IPC failed or timed out. Disable the daemon for the child
            // process.
            fallbackCommand.erase(std::remove(fallbackCommand.begin() + 1, fallbackCommand.end(), "--daemon"),
                                  fallbackCommand.end());
            fallbackCommand.emplace_back("--no-daemon");
        }
        const std::vector<std::string> k_DropHint{"AGNI_INTERNAL_NOOP_CHECKED", "AGNI_INTERNAL_CHECK_CACHE_CHECKED"};
        auto captured = Agni::TryCaptureProcess(fallbackCommand, SIZE_MAX, false, 0, nullptr,
                                                k_CompilerMatchesToolchain ? nullptr : &k_DropHint, &origin);
        if (!captured)
        {
            return std::unexpected(Project::Error("PKG0002", captured.error()));
        }
        out.m_Compiler = std::move(*captured);
    }
    if (m_ExplainCache && !request.m_NoopExplain.empty())
    {
#ifdef _WIN32
        std::string translated;
        for (const char k_C : request.m_NoopExplain)
        {
            if (k_C == '\n')
            {
                translated += '\r';
            }
            translated += k_C;
        }
        out.m_Compiler->m_Err = translated + out.m_Compiler->m_Err;
#else
        out.m_Compiler->m_Err = request.m_NoopExplain + out.m_Compiler->m_Err;
#endif
    }
    out.m_Phases.push_back({request.m_Checking ? "compiler_check" : "compiler_build_and_link",
                            ElapsedMilliseconds(k_PhaseStart), std::nullopt});
    return {};
}
} // namespace Agni::Cli
