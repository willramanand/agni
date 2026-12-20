#include "daemon/ServerSpawn.hpp"

#include "daemon.hpp"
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

namespace crux {
namespace fs = std::filesystem;

namespace daemon_internal {

fs::path daemon_neutral_working_dir(const fs::path& fallback_exe) {
#ifdef _WIN32
    wchar_t buf[MAX_PATH + 1]{};
    const UINT n = GetSystemDirectoryW(buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return fs::path(std::wstring(buf, n));
    }
    const UINT wn = GetWindowsDirectoryW(buf, MAX_PATH);
    if (wn > 0 && wn < MAX_PATH) {
        return fs::path(std::wstring(buf, wn));
    }
    if (!fallback_exe.empty() && fallback_exe.has_parent_path()) {
        return fallback_exe.parent_path();
    }
    return {};
#else
    (void)fallback_exe;
    return fs::path("/");
#endif
}

} // namespace daemon_internal

bool daemon_spawn_server_process(const fs::path& compiler_exe, std::optional<uint64_t> idle_secs,
                                 std::optional<uint64_t> max_rss_mib, uint32_t pool_slot) {
#ifdef _WIN32
    std::wstring cmdline =
        daemon_internal::quote_win_arg(compiler_exe.wstring()) + L" --daemon-serve";
    if (pool_slot > 0) {
        cmdline += L" --pool-slot=" + std::to_wstring(pool_slot);
    }
    if (idle_secs) {
        cmdline += L" --idle-timeout=" + std::to_wstring(*idle_secs);
    }
    if (max_rss_mib) {
        cmdline += L" --max-rss-mib=" + std::to_wstring(*max_rss_mib);
    }
    const fs::path neutral_dir = daemon_internal::daemon_neutral_working_dir(compiler_exe);
    const std::wstring neutral_wide = neutral_dir.wstring();
    const wchar_t* cwd_arg = neutral_wide.empty() ? nullptr : neutral_wide.c_str();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const DWORD base_flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    std::wstring cmd_copy = cmdline;
    BOOL ok = CreateProcessW(compiler_exe.c_str(), cmd_copy.data(), nullptr, nullptr, FALSE,
                             base_flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, cwd_arg, &si, &pi);
    if (!ok) {
        // Parent job object may disallow breakaway: retry without CREATE_BREAKAWAY_FROM_JOB.
        cmd_copy = cmdline;
        ok = CreateProcessW(compiler_exe.c_str(), cmd_copy.data(), nullptr, nullptr, FALSE,
                            base_flags, nullptr, cwd_arg, &si, &pi);
    }
    if (!ok) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    std::vector<std::string> args;
    args.push_back(compiler_exe.string());
    args.push_back("--daemon-serve");
    if (pool_slot > 0) {
        args.push_back("--pool-slot=" + std::to_string(pool_slot));
    }
    if (idle_secs) {
        args.push_back("--idle-timeout=" + std::to_string(*idle_secs));
    }
    if (max_rss_mib) {
        args.push_back("--max-rss-mib=" + std::to_string(*max_rss_mib));
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        // Grandchild double-fork so the daemon is reparented to init (no zombies) and fully
        // detached from the caller's session & stdio pipes.
        (void)::setsid();
        const pid_t grand = ::fork();
        if (grand != 0) {
            ::_exit(grand < 0 ? 1 : 0);
        }
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)::dup2(devnull, 0);
            (void)::dup2(devnull, 1);
            (void)::dup2(devnull, 2);
            if (devnull > 2) {
                ::close(devnull);
            }
        }
        daemon_close_inherited_fds();
        (void)::chdir("/");
        std::vector<char*> cargv;
        cargv.reserve(args.size() + 1);
        for (auto& a : args) {
            cargv.push_back(a.data());
        }
        cargv.push_back(nullptr);
        ::execv(compiler_exe.c_str(), cargv.data());
        ::_exit(127);
    }
    // Reap intermediate child immediately.
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return true;
#endif
}

bool daemon_start_detached(const fs::path& compiler_exe, std::string_view build_id,
                           std::optional<uint64_t> idle_secs, std::optional<uint64_t> max_rss_mib,
                           uint32_t pool_slot) {
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, pool_slot);
    if (addr.empty()) {
        return false;
    }
    // Fast check if already running.
    if (daemon_query_status(build_id, compiler_exe, pool_slot)) {
        return true;
    }

    std::optional<uint64_t> effective_idle = idle_secs;
    if (!effective_idle && pool_slot > 0) {
        effective_idle =
            std::min<uint64_t>(resolve_daemon_idle_secs(), daemon_pool_worker_idle_secs);
    }
    if (!daemon_spawn_server_process(compiler_exe, effective_idle, max_rss_mib, pool_slot)) {
        return false;
    }

    // Poll until the spawned daemon binds and answers STATUS (bounded wait).
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(daemon_spawn_wait_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (daemon_query_status(build_id, compiler_exe, pool_slot)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

void daemon_close_inherited_fds() noexcept {
#ifndef _WIN32
    const long max_fd = ::sysconf(_SC_OPEN_MAX);
    const int limit = max_fd > 3 ? static_cast<int>(std::min<long>(max_fd, 4096L)) : 256;
    for (int fd = 3; fd < limit; ++fd) {
        ::close(fd);
    }
#endif
}

} // namespace crux
