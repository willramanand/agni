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
#include "CompilerIdentity.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonBudget.hpp"
#include "driver/IdentityRecord.hpp"
#include "platform/Environment.hpp"
#include "platform/Subprocess.hpp"
#include "support/count/ParseCount.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
auto RunDaemonCommand(int argc, const char* const* argv) -> int
{
    const std::string k_Sub = argc >= 3 ? std::string(argv[2]) : std::string();
    if (k_Sub != "status" && k_Sub != "stop" && k_Sub != "start")
    {
        std::cerr << "usage: " << Agni::k_ToolName
                  << " daemon start [--idle-timeout=N] [--max-rss-mib=M] [--budget-profile=P] [--cache-budget=SIZE]"
                     " | status [--format json] | stop\n";
        return 1;
    }
    const auto k_CompilerRes = Agni::TryExecutablePath();
    if (!k_CompilerRes)
    {
        std::cerr << Agni::k_ToolName << ": error: " << k_CompilerRes.error() << '\n';
        return 1;
    }
    const std::filesystem::path& compiler = *k_CompilerRes;
    const bool k_Sibling = CompilerHasIdentity(compiler, Agni::k_CompilerBuildId);
    if (k_Sub == "status")
    {
        bool json = false;
        for (int i = 3; i < argc; ++i)
        {
            const std::string_view k_Arg(argv[i]);
            if ((k_Arg == "--format" && i + 1 < argc && std::string_view(argv[i + 1]) == "json") || k_Arg == "--json")
            {
                json = true;
            }
        }
        if (k_Sibling)
        {
            const auto k_Workers = Agni::DaemonQueryAllStatus(Agni::k_CompilerBuildId, compiler);
            if (json)
            {
                std::cout << Agni::FormatDaemonStatusJson(
                    k_Workers, Agni::k_CompilerBuildId, Agni::DaemonEndpointAddress(Agni::k_CompilerBuildId, compiler));
            }
            else
            {
                std::cout << Agni::FormatDaemonStatusHuman(k_Workers);
            }
            return k_Workers.empty() ? 1 : 0;
        }
        std::vector<std::string> cmd{compiler.string(), "--daemon-status"};
        for (int i = 3; i < argc; ++i)
        {
            cmd.emplace_back(argv[i]);
        }
        const auto k_Res = Agni::TryCaptureProcess(cmd);
        if (!k_Res)
        {
            std::cerr << Agni::k_ToolName << ": error: " << k_Res.error() << '\n';
            return 1;
        }
        Relay(std::cout, k_Res->m_Out);
        Relay(std::cerr, k_Res->m_Err);
        return k_Res->m_ExitCode;
    }
    if (k_Sub == "stop")
    {
        if (k_Sibling)
        {
            const std::uint32_t k_Stopped = Agni::DaemonRequestStopAll(Agni::k_CompilerBuildId, compiler);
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
        const auto k_Res = Agni::TryCaptureProcess({compiler.string(), "--daemon-stop"});
        if (!k_Res)
        {
            std::cerr << Agni::k_ToolName << ": error: " << k_Res.error() << '\n';
            return 1;
        }
        Relay(std::cout, k_Res->m_Out);
        Relay(std::cerr, k_Res->m_Err);
        return k_Res->m_ExitCode;
    }
    // `agni daemon start [--idle-timeout=N] [--max-rss-mib=M] [--budget-profile=P] [--cache-budget=SIZE]`
    std::optional<std::uint64_t> idleSecs;
    std::optional<std::uint64_t> maxRssMib;
    std::optional<std::string> budgetProfile;
    std::optional<std::uint64_t> cacheBudgetBytes;
    constexpr std::string_view k_BudgetProfilePrefix = "--budget-profile=";
    constexpr std::string_view k_CacheBudgetPrefix = "--cache-budget=";
    for (int i = 3; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg.starts_with("--idle-timeout="))
        {
            idleSecs = Agni::ParseCount(k_Arg.substr(15));
            if (!idleSecs)
            {
                std::cerr << Agni::k_ToolName << ": error: --idle-timeout takes a positive integer\n";
                return 1;
            }
        }
        else if (k_Arg.starts_with("--max-rss-mib="))
        {
            maxRssMib = Agni::ParseCount(k_Arg.substr(14));
            if (!maxRssMib)
            {
                std::cerr << Agni::k_ToolName << ": error: --max-rss-mib takes a positive integer\n";
                return 1;
            }
        }
        else if (k_Arg.starts_with(k_BudgetProfilePrefix))
        {
            const std::string_view k_Val = k_Arg.substr(k_BudgetProfilePrefix.size());
            const auto k_Profile = Agni::ParseDaemonBudgetProfile(k_Val);
            if (!k_Profile)
            {
                std::cerr << Agni::k_ToolName
                          << ": error: --budget-profile expects low, balanced, performance, or workstation\n";
                return 1;
            }
            budgetProfile = std::string(Agni::DaemonBudgetProfileName(*k_Profile));
        }
        else if (k_Arg.starts_with(k_CacheBudgetPrefix))
        {
            const std::string_view k_Val = k_Arg.substr(k_CacheBudgetPrefix.size());
            cacheBudgetBytes = Agni::ParseDaemonBudgetSize(k_Val);
            if (!cacheBudgetBytes)
            {
                std::cerr << Agni::k_ToolName << ": error: --cache-budget expects a valid byte size\n";
                return 1;
            }
        }
        else
        {
            std::cerr << Agni::k_ToolName << ": error: unknown daemon start option: " << k_Arg << '\n';
            return 1;
        }
    }
    const std::optional<std::string_view> k_ProfileView =
        budgetProfile ? std::optional<std::string_view>(*budgetProfile) : std::nullopt;
    if (k_Sibling)
    {
        if (!Agni::DaemonStartDetached(compiler, Agni::k_CompilerBuildId, idleSecs, maxRssMib, 0, k_ProfileView,
                                       cacheBudgetBytes))
        {
            std::cerr << Agni::k_ToolName << ": error: compiler daemon did not become ready in time\n";
            return 1;
        }
        const auto k_Workers = Agni::DaemonQueryAllStatus(Agni::k_CompilerBuildId, compiler);
        std::cout << Agni::FormatDaemonStatusHuman(k_Workers);
        return 0;
    }
    // Unverified pair: use the selected compiler's own management CLI.
    const auto k_CheckRunning = [&]()
    {
        return Agni::TryCaptureProcess({compiler.string(), "--daemon-status"});
    };
    if (auto st = k_CheckRunning(); st && st->m_ExitCode == 0)
    {
        Relay(std::cout, st->m_Out);
        return 0;
    }
    const bool k_Spawned =
        Agni::DaemonSpawnServerProcess(compiler, idleSecs, maxRssMib, 0, k_ProfileView, cacheBudgetBytes);
    if (!k_Spawned)
    {
        std::cerr << Agni::k_ToolName << ": error: failed to start compiler daemon\n";
        return 1;
    }
    const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
    while (std::chrono::steady_clock::now() < k_Deadline)
    {
        if (auto st = k_CheckRunning(); st && st->m_ExitCode == 0)
        {
            Relay(std::cout, st->m_Out);
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::cerr << Agni::k_ToolName << ": error: compiler daemon did not become ready in time\n";
    return 1;
}
} // namespace Agni::Cli
