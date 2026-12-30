#include "daemon/ServerSpawn.hpp"

#include "Daemon.hpp"
#include "daemon/DaemonBudget.hpp"
#include "daemon/Transport.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace Agni
{
namespace Fs = std::filesystem;

namespace DaemonInternal
{

auto DaemonNeutralWorkingDir(const Fs::path& fallbackExe) -> Fs::path
{
#ifdef _WIN32
    wchar_t buf[MAX_PATH + 1]{};
    const UINT k_N = GetSystemDirectoryW(buf, MAX_PATH);
    if (k_N > 0 && k_N < MAX_PATH)
    {
        return Fs::path(std::wstring(buf, k_N));
    }
    const UINT k_Wn = GetWindowsDirectoryW(buf, MAX_PATH);
    if (k_Wn > 0 && k_Wn < MAX_PATH)
    {
        return Fs::path(std::wstring(buf, k_Wn));
    }
    if (!fallbackExe.empty() && fallbackExe.has_parent_path())
    {
        return fallbackExe.parent_path();
    }
    return {};
#else
    (void)fallbackExe;
    return Fs::path("/");
#endif
}

} // namespace DaemonInternal

auto DaemonSpawnServerProcess(const Fs::path& compilerExe, std::optional<uint64_t> idleSecs,
                              std::optional<uint64_t> maxRssMib, uint32_t poolSlot,
                              std::optional<std::string_view> budgetProfile, std::optional<uint64_t> cacheBudgetBytes)
    -> bool
{
    std::optional<std::string_view> canonicalProfile;
    if (budgetProfile)
    {
        const auto k_ParsedProfile = ParseDaemonBudgetProfile(*budgetProfile);
        if (!k_ParsedProfile)
        {
            return false;
        }
        canonicalProfile = DaemonBudgetProfileName(*k_ParsedProfile);
    }
#ifdef _WIN32
    std::wstring cmdline = DaemonInternal::QuoteWinArg(compilerExe.wstring()) + L" --daemon-serve";
    if (poolSlot > 0)
    {
        cmdline += L" --pool-slot=" + std::to_wstring(poolSlot);
    }
    if (idleSecs)
    {
        cmdline += L" --idle-timeout=" + std::to_wstring(*idleSecs);
    }
    if (maxRssMib)
    {
        cmdline += L" --max-rss-mib=" + std::to_wstring(*maxRssMib);
    }
    if (canonicalProfile)
    {
        cmdline +=
            L" " + DaemonInternal::QuoteWinArg(L"--budget-profile=" + DaemonInternal::Utf8ToUtf16(*canonicalProfile));
    }
    if (cacheBudgetBytes)
    {
        cmdline += L" --cache-budget=" + std::to_wstring(*cacheBudgetBytes);
    }
    const Fs::path k_NeutralDir = DaemonInternal::DaemonNeutralWorkingDir(compilerExe);
    const std::wstring k_NeutralWide = k_NeutralDir.wstring();
    const wchar_t* cwdArg = k_NeutralWide.empty() ? nullptr : k_NeutralWide.c_str();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const DWORD k_BaseFlags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    std::wstring cmdCopy = cmdline;
    BOOL ok = CreateProcessW(compilerExe.c_str(), cmdCopy.data(), nullptr, nullptr, FALSE,
                             k_BaseFlags | CREATE_BREAKAWAY_FROM_JOB, nullptr, cwdArg, &si, &pi);
    if (!ok)
    {
        // Parent job object may disallow breakaway: retry without CREATE_BREAKAWAY_FROM_JOB.
        cmdCopy = cmdline;
        ok = CreateProcessW(compilerExe.c_str(), cmdCopy.data(), nullptr, nullptr, FALSE, k_BaseFlags, nullptr, cwdArg,
                            &si, &pi);
    }
    if (!ok)
    {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    std::vector<std::string> args;
    args.push_back(compilerExe.string());
    args.push_back("--daemon-serve");
    if (poolSlot > 0)
    {
        args.push_back("--pool-slot=" + std::to_string(poolSlot));
    }
    if (idleSecs)
    {
        args.push_back("--idle-timeout=" + std::to_string(*idleSecs));
    }
    if (maxRssMib)
    {
        args.push_back("--max-rss-mib=" + std::to_string(*maxRssMib));
    }
    if (canonicalProfile)
    {
        args.push_back("--budget-profile=" + std::string(*canonicalProfile));
    }
    if (cacheBudgetBytes)
    {
        args.push_back("--cache-budget=" + std::to_string(*cacheBudgetBytes));
    }
    const pid_t k_Pid = ::fork();
    if (k_Pid < 0)
    {
        return false;
    }
    if (k_Pid == 0)
    {
        // Grandchild double-fork so the daemon is reparented to init (no zombies) and fully
        // detached from the caller's session & stdio pipes.
        (void)::setsid();
        const pid_t k_Grand = ::fork();
        if (k_Grand != 0)
        {
            ::_exit(k_Grand < 0 ? 1 : 0);
        }
        const int k_DevNull = ::open("/dev/null", O_RDWR);
        if (k_DevNull >= 0)
        {
            (void)::dup2(k_DevNull, 0);
            (void)::dup2(k_DevNull, 1);
            (void)::dup2(k_DevNull, 2);
            if (k_DevNull > 2)
            {
                ::close(k_DevNull);
            }
        }
        DaemonCloseInheritedFds();
        (void)::chdir("/");
        std::vector<char*> cargv;
        cargv.reserve(args.size() + 1);
        for (auto& a : args)
        {
            cargv.push_back(a.data());
        }
        cargv.push_back(nullptr);
        ::execv(compilerExe.c_str(), cargv.data());
        ::_exit(127);
    }
    // Reap intermediate child immediately.
    int status = 0;
    while (::waitpid(k_Pid, &status, 0) < 0 && errno == EINTR)
    {
    }
    return true;
#endif
}

auto DaemonStartDetached(const Fs::path& compilerExe, std::string_view buildId, std::optional<uint64_t> idleSecs,
                         std::optional<uint64_t> maxRssMib, uint32_t poolSlot,
                         std::optional<std::string_view> budgetProfile, std::optional<uint64_t> cacheBudgetBytes)
    -> bool
{
    if (budgetProfile && !ParseDaemonBudgetProfile(*budgetProfile))
    {
        return false;
    }
    const std::string k_Addr = DaemonEndpointAddress(buildId, compilerExe, poolSlot);
    if (k_Addr.empty())
    {
        return false;
    }
    // Fast check if already running.
    if (DaemonQueryStatus(buildId, compilerExe, poolSlot))
    {
        return true;
    }

    std::optional<uint64_t> effectiveIdle = idleSecs;
    if (!effectiveIdle && poolSlot > 0)
    {
        effectiveIdle = std::min<uint64_t>(ResolveDaemonIdleSecs(), k_DaemonPoolWorkerIdleSecs);
    }
    if (!DaemonSpawnServerProcess(compilerExe, effectiveIdle, maxRssMib, poolSlot, budgetProfile, cacheBudgetBytes))
    {
        return false;
    }

    // Poll until the spawned daemon binds and answers STATUS (bounded wait).
    const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(k_DaemonSpawnWaitMs);
    while (std::chrono::steady_clock::now() < k_Deadline)
    {
        if (DaemonQueryStatus(buildId, compilerExe, poolSlot))
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

void DaemonCloseInheritedFds() noexcept
{
#ifndef _WIN32
    const long k_MaxFd = ::sysconf(_SC_OPEN_MAX);
    const int k_Limit = k_MaxFd > 3 ? static_cast<int>(std::min<long>(k_MaxFd, 4096L)) : 256;
    for (int fd = 3; fd < k_Limit; ++fd)
    {
        ::close(fd);
    }
#endif
}

} // namespace Agni
