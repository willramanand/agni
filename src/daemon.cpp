#include "daemon.hpp"
#include "daemon/Transport.hpp"
#include "daemon/WireProtocol.hpp"

#include "base/hash.h"
#include "compiler_identity.hpp"
#include "daemon/snapshot_cache.h"
#include "native_tools.hpp"
#include "platform/environment.h"
#include "platform/process_tuning.h"
#include "protocol/json_string.h"
#include "support/tool_name.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
// windows.h first: these use its types.
#include <aclapi.h>
#include <io.h>
#include <process.h>
#include <psapi.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/ucred.h>
#endif
extern char** environ;
#endif

namespace crux {
namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_is_server_process{false};
std::atomic<bool> g_stop_requested{false};

#ifdef _WIN32
std::atomic<HANDLE> g_stop_event{nullptr};

BOOL WINAPI daemon_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
        ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_SHUTDOWN_EVENT) {
        g_stop_requested.store(true, std::memory_order_release);
        if (HANDLE ev = g_stop_event.load(std::memory_order_acquire)) {
            SetEvent(ev);
        }
        return TRUE;
    }
    return FALSE;
}

void daemon_signal_handler(int) {
    g_stop_requested.store(true, std::memory_order_release);
    if (HANDLE ev = g_stop_event.load(std::memory_order_acquire)) {
        SetEvent(ev);
    }
}
#else
void daemon_signal_handler(int) {
    g_stop_requested.store(true, std::memory_order_release);
}
#endif

using daemon_internal::ascii_iequals;
using daemon_internal::ascii_istarts_with;
using daemon_internal::current_user_identity;
using daemon_internal::send_rpc;
#ifdef _WIN32
using daemon_internal::build_owner_only_sd;
using daemon_internal::pipe_wait_client_close_bounded;
using daemon_internal::pipe_write_exact_overlapped;
using daemon_internal::query_process_identity;
using daemon_internal::quote_win_arg;
using daemon_internal::read_frame_from_pipe_overlapped;
using daemon_internal::utf16_to_utf8;
using daemon_internal::utf8_to_utf16;
using daemon_internal::verify_windows_pipe_client_identity;
using daemon_internal::WindowsProcessIdentity;
#else
using daemon_internal::ensure_secure_socket_dir;
using daemon_internal::fd_write_exact;
using daemon_internal::read_frame_from_fd;
using daemon_internal::verify_peer_uid;
#endif

std::optional<uint64_t> parse_u64_env(std::string_view text) {
    if (text.empty() || text.size() > 20) {
        return std::nullopt;
    }
    uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), val);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return val;
}

} // namespace

// --- Endpoint & environment policy ---

std::string daemon_endpoint_key_for_identity(std::string_view build_id,
                                             const fs::path& compiler_exe,
                                             std::string_view user_identity, uint32_t integrity_rid,
                                             bool elevated, uint32_t pool_slot) {
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(compiler_exe, ec);
    const std::string exe_str = (ec ? compiler_exe : canonical).generic_string();
    const std::string id_override = AgniEnv("DAEMON_ID").value_or("");
    const std::string sock_override = AgniEnv("DAEMON_SOCKET").value_or("");

    Hasher h;
    // These libraries are loaded once per process. Keep a request for a different
    // native toolchain out of a running worker with an older in-process LLVM.
    h.Update("agni-daemon-endpoint-3\n");
    const auto native = native_tools::loaded_identity();
    h.Update(std::to_string(native.size())).Update(":").Update(native).Update("\n");
    h.Update(std::to_string(build_id.size())).Update(":").Update(build_id).Update("\n");
    h.Update(std::to_string(exe_str.size())).Update(":").Update(exe_str).Update("\n");
    h.Update(std::to_string(user_identity.size())).Update(":").Update(user_identity).Update("\n");
    h.Update("il:").Update(std::to_string(integrity_rid)).Update("\n");
    h.Update("elev:").Update(elevated ? "1\n" : "0\n");
    h.Update(std::to_string(id_override.size())).Update(":").Update(id_override).Update("\n");
    h.Update(std::to_string(sock_override.size())).Update(":").Update(sock_override).Update("\n");
    if (pool_slot > 0) {
        h.Update("pool:").Update(std::to_string(pool_slot)).Update("\n");
    }
    return h.GetHexDigest().substr(0, 32);
}

std::string daemon_endpoint_key(std::string_view build_id, const fs::path& compiler_exe,
                                uint32_t pool_slot) {
    const std::string user = current_user_identity();
    uint32_t integrity_rid = 0;
    bool elevated = false;
#ifdef _WIN32
    WindowsProcessIdentity self_id;
    if (query_process_identity(GetCurrentProcess(), self_id)) {
        integrity_rid = static_cast<uint32_t>(self_id.integrity_rid);
        elevated = self_id.elevated;
    }
#endif
    return daemon_endpoint_key_for_identity(build_id, compiler_exe, user, integrity_rid, elevated,
                                            pool_slot);
}

std::string daemon_endpoint_address(std::string_view build_id, const fs::path& compiler_exe,
                                    uint32_t pool_slot) {
    const auto sock_override = AgniEnv("DAEMON_SOCKET");
#ifdef _WIN32
    if (sock_override && !sock_override->empty() && sock_override->starts_with(R"(\\.\pipe\)")) {
        if (pool_slot > 0) {
            return *sock_override + "-pool-" + std::to_string(pool_slot);
        }
        return *sock_override;
    }
    return std::string(R"(\\.\pipe\agni-daemon-)") +
           daemon_endpoint_key(build_id, compiler_exe, pool_slot);
#else
    if (sock_override && !sock_override->empty()) {
        const fs::path p(*sock_override);
        if (p.is_absolute()) {
            if (pool_slot > 0) {
                return p.string() + ".pool-" + std::to_string(pool_slot);
            }
            return p.string();
        }
    }
    fs::path base;
    if (const auto xdg = EnvironmentValue("XDG_RUNTIME_DIR"); xdg && !xdg->empty()) {
        const fs::path xdg_path(*xdg);
        if (xdg_path.is_absolute()) {
            base = xdg_path / "agni";
        }
    }
    if (base.empty()) {
        if (const auto home = EnvironmentValue("HOME"); home && !home->empty()) {
            const fs::path home_path(*home);
            if (home_path.is_absolute()) {
                base = home_path / ".cache" / "agni";
            }
        }
    }
    if (base.empty()) {
        return {};
    }
    return (base / ("daemon-" + daemon_endpoint_key(build_id, compiler_exe, pool_slot) + ".sock"))
        .string();
#endif
}

std::optional<bool> daemon_env_enabled() {
    const auto val = AgniEnv("DAEMON");
    if (!val || val->empty()) {
        return std::nullopt;
    }
    if (ascii_iequals(*val, "1") || ascii_iequals(*val, "on") || ascii_iequals(*val, "auto") ||
        ascii_iequals(*val, "true")) {
        return true;
    }
    if (ascii_iequals(*val, "0") || ascii_iequals(*val, "off") || ascii_iequals(*val, "false")) {
        return false;
    }
    return std::nullopt;
}

uint64_t resolve_daemon_idle_secs(std::optional<uint64_t> flag_override) {
    if (flag_override) {
        return std::clamp<uint64_t>(*flag_override, 1, 86400);
    }
    if (const auto env = AgniEnv("DAEMON_IDLE_SECS"); env && !env->empty()) {
        if (const auto parsed = parse_u64_env(*env)) {
            return std::clamp<uint64_t>(*parsed, 1, 86400);
        }
    }
    return daemon_default_idle_secs;
}

uint64_t resolve_daemon_max_rss_mib(std::optional<uint64_t> flag_override) {
    if (flag_override) {
        return std::clamp<uint64_t>(*flag_override, 64, 65536);
    }
    if (const auto env = AgniEnv("DAEMON_MAX_RSS_MIB"); env && !env->empty()) {
        if (const auto parsed = parse_u64_env(*env)) {
            return std::clamp<uint64_t>(*parsed, 64, 65536);
        }
    }
    return daemon_default_max_rss_mib;
}

uint32_t resolve_daemon_max_workers() {
    if (const auto env = AgniEnv("DAEMON_MAX_WORKERS"); env && !env->empty()) {
        if (const auto parsed = parse_u64_env(*env)) {
            return static_cast<uint32_t>(std::clamp<uint64_t>(*parsed, 1, daemon_max_pool_workers));
        }
    }
    return daemon_max_pool_workers;
}

bool daemon_should_bypass(int argc, const char* const* argv) {
    if (argc < 2) {
        return true;
    }
    // Check environment overrides that require direct execution / fault injection / verification.
    if (const auto no_inc = AgniEnv("NO_INCREMENTAL");
        no_inc && !no_inc->empty() && *no_inc != "0") {
        return true;
    }
    if (const auto verify = AgniEnv("VERIFY_INCREMENTAL");
        verify && !verify->empty() && *verify != "0") {
        return true;
    }
    // Bypass whenever any AGNI_INTERNAL_* env var is set EXCEPT an explicit
    // safe allowlist so `static const` latched fault/limit hooks can never poison the daemon.
    auto is_safe_internal_var = [](std::string_view key) {
        return ascii_iequals(key, "AGNI_INTERNAL_VENDOR_ROOT") ||
               ascii_iequals(key, "AGNI_INTERNAL_NOOP_CHECKED") ||
               ascii_iequals(key, "AGNI_INTERNAL_TIMINGS_ORIGIN");
    };
    bool has_unsafe_internal = false;
#ifdef _WIN32
    if (LPWCH block = GetEnvironmentStringsW()) {
        for (const wchar_t* cur = block; *cur != L'\0';) {
            const size_t len = std::wcslen(cur);
            const std::wstring_view entry(cur, len);
            cur += len + 1;
            if (entry.empty() || entry[0] == L'=') {
                continue;
            }
            const size_t eq = entry.find(L'=');
            if (eq == std::wstring_view::npos || eq == 0) {
                continue;
            }
            const std::string key = utf16_to_utf8(entry.substr(0, eq));
            if (ascii_istarts_with(key, "AGNI_INTERNAL_") && !is_safe_internal_var(key)) {
                const std::wstring_view val = entry.substr(eq + 1);
                if (!val.empty()) {
                    has_unsafe_internal = true;
                    break;
                }
            }
        }
        FreeEnvironmentStringsW(block);
    }
#else
    if (environ) {
        for (char** cur = environ; *cur != nullptr; ++cur) {
            const std::string_view entry(*cur);
            const size_t eq = entry.find('=');
            if (eq == std::string_view::npos || eq == 0) {
                continue;
            }
            const std::string_view key = entry.substr(0, eq);
            if (ascii_istarts_with(key, "AGNI_INTERNAL_") && !is_safe_internal_var(key)) {
                if (eq + 1 < entry.size()) {
                    has_unsafe_internal = true;
                    break;
                }
            }
        }
    }
#endif
    if (has_unsafe_internal) {
        return true;
    }

    const std::string_view cmd = argv[1];
    if (cmd == "help" || cmd == "--help" || cmd == "-h" || cmd == "--version" ||
        cmd == "capabilities" || cmd == "run" || cmd == "doc" || cmd == "--lsp" ||
        cmd == "--daemon-serve" || cmd == "--daemon-status" || cmd == "--daemon-stop") {
        return true;
    }
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--no-daemon" || arg == "--no-incremental" || arg == "--verify-incremental" ||
            arg == "--daemon-serve" || arg == "--daemon-status" || arg == "--daemon-stop" ||
            arg == "--help" || arg == "-h" || arg == "--version" || arg == "--emit-llvm" ||
            arg == "--lsp" || arg == "-" || arg.starts_with("--dump-")) {
            return true;
        }
    }
    return false;
}

bool daemon_should_bypass(const std::vector<std::string>& argv) {
    std::vector<const char*> ptrs;
    ptrs.reserve(argv.size());
    for (const auto& a : argv) {
        ptrs.push_back(a.c_str());
    }
    return daemon_should_bypass(static_cast<int>(ptrs.size()), ptrs.data());
}

bool is_daemon_forwarded_env_key(std::string_view key) {
    if (key.empty()) {
        return false;
    }
    if (ascii_istarts_with(key, "AGNI_")) {
        // Never forward daemon transport/toggle vars that could recurse or confuse endpoint state.
        if (ascii_iequals(key, "AGNI_DAEMON") || ascii_iequals(key, "AGNI_DAEMON_ID") ||
            ascii_iequals(key, "AGNI_DAEMON_SOCKET") ||
            ascii_iequals(key, "AGNI_DAEMON_IDLE_SECS") ||
            ascii_iequals(key, "AGNI_DAEMON_MAX_RSS_MIB") ||
            ascii_iequals(key, "AGNI_DAEMON_MAX_WORKERS")) {
            return false;
        }
        return true;
    }
    static constexpr std::string_view kAllowed[] = {
        "PATH",
        "PATHEXT",
        "LOCALAPPDATA",
        "APPDATA",
        "USERPROFILE",
        "HOMEDRIVE",
        "HOMEPATH",
        "HOME",
        "XDG_CACHE_HOME",
        "XDG_CONFIG_HOME",
        "XDG_RUNTIME_DIR",
        "TEMP",
        "TMP",
        "TMPDIR",
        "SYSTEMROOT",
        "WINDIR",
        "COMSPEC",
        "VCINSTALLDIR",
        "VCToolsInstallDir",
        "WindowsSdkDir",
        "INCLUDE",
        "LIB",
        "LIBPATH",
        "NO_COLOR",
        "FORCE_COLOR",
        "CLICOLOR",
        "CLICOLOR_FORCE",
        "TERM",
        "COLORTERM",
        "CI",
        "TZ",
        "LANG",
        "LC_ALL",
    };
    for (const auto allowed : kAllowed) {
        if (ascii_iequals(key, allowed)) {
            return true;
        }
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> collect_daemon_client_env() {
    std::vector<std::pair<std::string, std::string>> env;
#ifdef _WIN32
    LPWCH block = GetEnvironmentStringsW();
    if (!block) {
        return env;
    }
    for (const wchar_t* cur = block; *cur != L'\0';) {
        const size_t len = std::wcslen(cur);
        const std::wstring_view entry(cur, len);
        cur += len + 1;
        // Skip Windows per-drive hidden vars like `=C:=...`
        if (entry.empty() || entry[0] == L'=') {
            continue;
        }
        const size_t eq = entry.find(L'=');
        if (eq == std::wstring_view::npos || eq == 0) {
            continue;
        }
        std::string key = utf16_to_utf8(entry.substr(0, eq));
        if (!is_daemon_forwarded_env_key(key)) {
            continue;
        }
        std::string val = utf16_to_utf8(entry.substr(eq + 1));
        env.emplace_back(std::move(key), std::move(val));
        if (env.size() >= daemon_max_env_count) {
            break;
        }
    }
    FreeEnvironmentStringsW(block);
#else
    if (environ) {
        for (char** cur = environ; *cur != nullptr; ++cur) {
            const std::string_view entry(*cur);
            const size_t eq = entry.find('=');
            if (eq == std::string_view::npos || eq == 0) {
                continue;
            }
            const std::string_view key = entry.substr(0, eq);
            if (!is_daemon_forwarded_env_key(key)) {
                continue;
            }
            env.emplace_back(std::string(key), std::string(entry.substr(eq + 1)));
            if (env.size() >= daemon_max_env_count) {
                break;
            }
        }
    }
#endif
    return env;
}

namespace {
std::string canonical_env_lookup_key(std::string_view key) {
    std::string out(key);
#ifdef _WIN32
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
#endif
    return out;
}
} // namespace

DaemonCompileReq build_daemon_compile_req(int argc, const char* const* argv) {
    std::vector<std::string> vec;
    vec.reserve(static_cast<size_t>(std::max(argc, 0)));
    for (int i = 0; i < argc; ++i) {
        vec.emplace_back(argv[i] ? argv[i] : "");
    }
    return build_daemon_compile_req(vec, {}, false);
}

DaemonCompileReq
build_daemon_compile_req(const std::vector<std::string>& argv,
                         const std::vector<std::pair<std::string, std::string>>& env_overrides,
                         bool capture_stdio) {
    DaemonCompileReq req;
    std::error_code ec;
    req.cwd = fs::current_path(ec).string();
    req.argv.reserve(argv.size());
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i > 0 && argv[i] == "--daemon") {
            continue;
        }
        req.argv.push_back(argv[i]);
    }
    req.env = collect_daemon_client_env();
    if (!env_overrides.empty()) {
        std::unordered_map<std::string, size_t> index_by_key;
        index_by_key.reserve(req.env.size() + env_overrides.size());
        for (size_t i = 0; i < req.env.size(); ++i) {
            index_by_key[canonical_env_lookup_key(req.env[i].first)] = i;
        }
        for (const auto& [k, v] : env_overrides) {
            if (!is_daemon_forwarded_env_key(k)) {
                continue;
            }
            const std::string canon = canonical_env_lookup_key(k);
            if (const auto it = index_by_key.find(canon); it != index_by_key.end()) {
                req.env[it->second].first = k;
                req.env[it->second].second = v;
            } else if (req.env.size() < daemon_max_env_count) {
                index_by_key.emplace(canon, req.env.size());
                req.env.emplace_back(k, v);
            }
        }
    }
    if (capture_stdio) {
        req.stdin_tty = false;
        req.stdout_tty = false;
        req.stderr_tty = false;
    } else {
#ifdef _WIN32
        auto is_console = [](DWORD std_handle) {
            const HANDLE h = GetStdHandle(std_handle);
            DWORD mode = 0;
            return h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode) != 0;
        };
        req.stdin_tty = is_console(STD_INPUT_HANDLE);
        req.stdout_tty = is_console(STD_OUTPUT_HANDLE);
        req.stderr_tty = is_console(STD_ERROR_HANDLE);
#else
        req.stdin_tty = ::isatty(0) != 0;
        req.stdout_tty = ::isatty(1) != 0;
        req.stderr_tty = ::isatty(2) != 0;
#endif
    }
    return req;
}

uint64_t daemon_current_rss_mib() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return static_cast<uint64_t>(pmc.WorkingSetSize) / (1024ULL * 1024ULL);
    }
    return 0;
#elif defined(__linux__)
    std::ifstream in("/proc/self/statm");
    uint64_t size_pages = 0, rss_pages = 0;
    if (in >> size_pages >> rss_pages) {
        const long page_size = ::sysconf(_SC_PAGESIZE);
        if (page_size > 0) {
            return (rss_pages * static_cast<uint64_t>(page_size)) / (1024ULL * 1024ULL);
        }
    }
    return 0;
#else
    struct rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
        return static_cast<uint64_t>(ru.ru_maxrss) / (1024ULL * 1024ULL);
#else
        return static_cast<uint64_t>(ru.ru_maxrss) / 1024ULL;
#endif
    }
    return 0;
#endif
}

bool daemon_is_server_process() noexcept {
    return g_is_server_process.load(std::memory_order_acquire);
}

void daemon_set_server_process(bool value) noexcept {
    g_is_server_process.store(value, std::memory_order_release);
}

// --- Client operations ---

std::optional<DaemonStatus> daemon_query_status(std::string_view build_id,
                                                const fs::path& compiler_exe, uint32_t pool_slot) {
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, pool_slot);
    if (addr.empty()) {
        return std::nullopt;
    }
    const auto req = encode_daemon_frame(DaemonMsgType::StatusReq, {});
    if (!req) {
        return std::nullopt;
    }
    DaemonFrame resp;
    bool not_found = false;
    if (!send_rpc(addr, *req, resp, daemon_connect_timeout_ms, not_found) ||
        resp.type != DaemonMsgType::StatusResp) {
        return std::nullopt;
    }
    DaemonStatus status;
    if (!decode_status_resp(resp.payload, status)) {
        return std::nullopt;
    }
    return status;
}

std::vector<DaemonWorkerStatus> daemon_query_all_status(std::string_view build_id,
                                                        const fs::path& compiler_exe) {
    std::vector<DaemonWorkerStatus> active;
    active.reserve(daemon_max_pool_workers);
    for (uint32_t slot = 0; slot < daemon_max_pool_workers; ++slot) {
        if (auto st = daemon_query_status(build_id, compiler_exe, slot)) {
            active.push_back(DaemonWorkerStatus{slot, std::move(*st)});
        }
    }
    return active;
}

namespace {
bool daemon_send_stop_once(std::string_view build_id, const fs::path& compiler_exe,
                           uint32_t pool_slot) {
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, pool_slot);
    if (addr.empty()) {
        return false;
    }
    const auto req = encode_daemon_frame(DaemonMsgType::StopReq, {});
    if (!req) {
        return false;
    }
    DaemonFrame resp;
    bool not_found = false;
    if (!send_rpc(addr, *req, resp, daemon_connect_timeout_ms, not_found) ||
        resp.type != DaemonMsgType::StopResp) {
        return false;
    }
    bool ok = false;
    return decode_stop_resp(resp.payload, ok) && ok;
}

void wait_endpoint_gone(std::string_view build_id, const fs::path& compiler_exe, uint32_t pool_slot,
                        uint32_t max_wait_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!daemon_query_status(build_id, compiler_exe, pool_slot)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
} // namespace

bool daemon_request_stop(std::string_view build_id, const fs::path& compiler_exe,
                         uint32_t pool_slot) {
    if (!daemon_send_stop_once(build_id, compiler_exe, pool_slot)) {
        return false;
    }
    wait_endpoint_gone(build_id, compiler_exe, pool_slot, 500);
    return true;
}

uint32_t daemon_request_stop_all(std::string_view build_id, const fs::path& compiler_exe) {
    std::vector<uint32_t> stopped_slots;
    for (uint32_t slot = 0; slot < daemon_max_pool_workers; ++slot) {
        if (daemon_send_stop_once(build_id, compiler_exe, slot)) {
            stopped_slots.push_back(slot);
        }
    }
    for (const uint32_t slot : stopped_slots) {
        wait_endpoint_gone(build_id, compiler_exe, slot, 500);
    }
    return static_cast<uint32_t>(stopped_slots.size());
}

namespace {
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
} // namespace

bool daemon_spawn_server_process(const fs::path& compiler_exe, std::optional<uint64_t> idle_secs,
                                 std::optional<uint64_t> max_rss_mib, uint32_t pool_slot) {
#ifdef _WIN32
    std::wstring cmdline = quote_win_arg(compiler_exe.wstring()) + L" --daemon-serve";
    if (pool_slot > 0) {
        cmdline += L" --pool-slot=" + std::to_wstring(pool_slot);
    }
    if (idle_secs) {
        cmdline += L" --idle-timeout=" + std::to_wstring(*idle_secs);
    }
    if (max_rss_mib) {
        cmdline += L" --max-rss-mib=" + std::to_wstring(*max_rss_mib);
    }
    const fs::path neutral_dir = daemon_neutral_working_dir(compiler_exe);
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

bool daemon_try_compile(std::string_view build_id, const fs::path& compiler_exe,
                        DaemonCompileReq req, DaemonCompileResp& resp, bool auto_spawn,
                        uint32_t pool_slot) {
    if (!valid_compiler_id(build_id)) {
        return false;
    }
    req.build_id = build_id;
    const uint32_t clamped_slot = pool_slot < daemon_max_pool_workers ? pool_slot : 0;
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, clamped_slot);
    if (addr.empty()) {
        return false;
    }
    const auto payload = encode_compile_req(req);
    if (!payload) {
        return false;
    }
    const auto frame = encode_daemon_frame(DaemonMsgType::CompileReq, *payload);
    if (!frame) {
        return false;
    }

    DaemonFrame raw_resp;
    bool not_found = false;
    if (!send_rpc(addr, *frame, raw_resp, daemon_compile_connect_timeout_ms, not_found)) {
        if (!not_found || !auto_spawn) {
            return false;
        }
        {
            static std::array<std::mutex, daemon_max_pool_workers> slot_spawn_mu;
            const std::lock_guard<std::mutex> lock(slot_spawn_mu[clamped_slot]);
            if (!daemon_start_detached(compiler_exe, build_id, std::nullopt, std::nullopt,
                                       clamped_slot)) {
                return false;
            }
        }
        not_found = false;
        if (!send_rpc(addr, *frame, raw_resp, daemon_compile_connect_timeout_ms, not_found)) {
            return false;
        }
    }
    if (raw_resp.type != DaemonMsgType::CompileResp) {
        return false;
    }
    return decode_compile_resp(raw_resp.payload, resp);
}

std::string format_daemon_status_json(const std::vector<DaemonWorkerStatus>& workers,
                                      std::string_view build_id,
                                      std::string_view primary_endpoint) {
    std::ostringstream oss;
    if (workers.empty()) {
        oss << "{\"status\":\"stopped\",\"build_id\":" << JsonString(std::string(build_id))
            << ",\"endpoint\":" << JsonString(std::string(primary_endpoint))
            << ",\"active_workers\":0,\"workers\":[]}\n";
        return oss.str();
    }
    const DaemonWorkerStatus* primary = &workers.front();
    uint64_t total_requests = 0;
    uint64_t total_snapshot_mem_hits = 0;
    for (const auto& w : workers) {
        total_requests += w.status.requests_served;
        total_snapshot_mem_hits += w.status.daemon_snapshot_mem_hit;
        if (w.slot == 0) {
            primary = &w;
        }
    }
    const auto& s = primary->status;
    oss << "{\"status\":\"running\",\"pid\":" << s.pid << ",\"uptime_secs\":" << s.uptime_secs
        << ",\"requests_served\":" << s.requests_served
        << ",\"total_requests_served\":" << total_requests << ",\"rss_mib\":" << s.rss_mib
        << ",\"cache_entries\":" << s.cache_entries
        << ",\"daemon_snapshot_mem_hit\":" << total_snapshot_mem_hits
        << ",\"build_id\":" << JsonString(s.build_id)
        << ",\"endpoint\":" << JsonString(s.endpoint) << ",\"active_workers\":" << workers.size()
        << ",\"workers\":[";
    for (size_t i = 0; i < workers.size(); ++i) {
        const auto& w = workers[i];
        if (i > 0) {
            oss << ',';
        }
        oss << "{\"slot\":" << w.slot << ",\"pid\":" << w.status.pid
            << ",\"uptime_secs\":" << w.status.uptime_secs
            << ",\"requests_served\":" << w.status.requests_served
            << ",\"rss_mib\":" << w.status.rss_mib
            << ",\"cache_entries\":" << w.status.cache_entries
            << ",\"daemon_snapshot_mem_hit\":" << w.status.daemon_snapshot_mem_hit
            << ",\"endpoint\":" << JsonString(w.status.endpoint) << '}';
    }
    oss << "]}\n";
    return oss.str();
}

std::string format_daemon_status_human(const std::vector<DaemonWorkerStatus>& workers) {
    std::ostringstream oss;
    if (workers.empty()) {
        oss << "Daemon status: stopped\n";
        return oss.str();
    }
    const DaemonWorkerStatus* primary = &workers.front();
    uint64_t total_requests = 0;
    for (const auto& w : workers) {
        total_requests += w.status.requests_served;
        if (w.slot == 0) {
            primary = &w;
        }
    }
    const auto& s = primary->status;
    oss << "Daemon status: running\n"
        << "  pid:             " << s.pid << '\n'
        << "  uptime_secs:     " << s.uptime_secs << '\n'
        << "  requests_served: " << s.requests_served << '\n'
        << "  rss_mib:         " << s.rss_mib << '\n'
        << "  cache_entries:   " << s.cache_entries << '\n'
        << "  snapshot_hits:   " << s.daemon_snapshot_mem_hit << '\n'
        << "  build_id:        " << s.build_id << '\n'
        << "  endpoint:        " << s.endpoint << '\n'
        << "  active_workers:  " << workers.size() << '\n';
    if (workers.size() > 1) {
        oss << "  total_requests:  " << total_requests << '\n';
        for (const auto& w : workers) {
            oss << "  worker " << w.slot << ": pid=" << w.status.pid
                << " requests=" << w.status.requests_served << " rss_mib=" << w.status.rss_mib
                << " cache_entries=" << w.status.cache_entries << '\n';
        }
    }
    return oss.str();
}

// --- Server loop (`agni --daemon-serve`) ---

int daemon_serve(const DaemonServeOptions& options, const DaemonCompileHandler& handler,
                 const DaemonEvictCallback& on_evict, const DaemonCacheCountCallback& cache_count) {
    const std::string endpoint_addr =
        daemon_endpoint_address(options.build_id, options.compiler_exe, options.pool_slot);
    if (endpoint_addr.empty()) {
        std::fprintf(stderr, "%s: daemon: cannot determine local IPC endpoint\n",
                     std::string(tool_name).c_str());
        return 1;
    }

    // Move to a neutral system working directory so an idle resident daemon never locks a
    // caller's project or temp directory on Windows or POSIX.
    if (const fs::path neutral_dir = daemon_neutral_working_dir(options.compiler_exe);
        !neutral_dir.empty()) {
        std::error_code cwd_ec;
        fs::current_path(neutral_dir, cwd_ec);
    }

    // Apply low background scheduling priority (BelowNormal + EcoQoS opt-out on Windows) so a
    // resident daemon never interferes with foreground interactive apps.
    SetProcessPriority(ResolveProcessPriority(""));
    daemon_set_server_process(true);
    g_stop_requested.store(false, std::memory_order_release);

    struct ServerReset {
        ~ServerReset() {
            daemon_set_server_process(false);
        }
    } server_reset;

    const auto started = std::chrono::steady_clock::now();
    auto elapsed_since_start_ms = [&]() -> int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - started)
            .count();
    };
    std::atomic<int64_t> last_activity_ms{0};
    std::atomic<uint64_t> requests_served{0};
    std::atomic<uint32_t> inflight_compiles{0};

    auto make_status = [&]() -> DaemonStatus {
        DaemonStatus s;
#ifdef _WIN32
        s.pid = static_cast<uint64_t>(_getpid());
#else
        s.pid = static_cast<uint64_t>(::getpid());
#endif
        s.uptime_secs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                                  std::chrono::steady_clock::now() - started)
                                                  .count());
        s.requests_served = requests_served.load(std::memory_order_acquire);
        s.rss_mib = daemon_current_rss_mib();
        s.cache_entries = cache_count ? cache_count() : 0;
        s.daemon_snapshot_mem_hit = DaemonSnapshotMemHitCount();
        s.build_id = options.build_id;
        s.endpoint = endpoint_addr;
        return s;
    };

    auto check_rss_guardrail = [&]() -> bool {
        if (options.max_rss_mib == 0) {
            return false;
        }
        if (daemon_current_rss_mib() <= options.max_rss_mib) {
            return false;
        }
        if (on_evict) {
            on_evict();
        }
        // Re-check after evicting in-memory caches: if still over cap, exit cleanly so the next
        // request spawns a fresh daemon.
        return daemon_current_rss_mib() > options.max_rss_mib;
    };

    // Dedicated serialized compile worker thread so STATUS and STOP requests answer immediately
    // on the listener thread without ever blocking behind an active compile, while CompileReq
    // execution remains strictly single-threaded per daemon process (zero shared-global races).
    constexpr size_t kMaxQueuedCompiles = 12;
    struct PendingCompile {
#ifdef _WIN32
        HANDLE pipe = INVALID_HANDLE_VALUE;
#else
        int client_fd = -1;
#endif
        DaemonCompileReq req;
    };
    std::mutex queue_mu;
    std::condition_variable queue_cv;
    std::deque<PendingCompile> compile_queue;
    bool queue_shutdown = false;

    auto close_pending_item = [](PendingCompile& item) {
#ifdef _WIN32
        if (item.pipe != INVALID_HANDLE_VALUE) {
            DisconnectNamedPipe(item.pipe);
            CloseHandle(item.pipe);
            item.pipe = INVALID_HANDLE_VALUE;
        }
#else
        if (item.client_fd >= 0) {
            ::close(item.client_fd);
            item.client_fd = -1;
        }
#endif
    };

    auto run_compile_worker = [&]() {
        for (;;) {
            PendingCompile item;
            {
                std::unique_lock<std::mutex> lock(queue_mu);
                queue_cv.wait(lock, [&] {
                    return queue_shutdown || g_stop_requested.load(std::memory_order_acquire) ||
                           !compile_queue.empty();
                });
                if (g_stop_requested.load(std::memory_order_acquire)) {
                    std::deque<PendingCompile> dropped;
                    dropped.swap(compile_queue);
                    lock.unlock();
                    for (auto& d : dropped) {
                        close_pending_item(d);
                        inflight_compiles.fetch_sub(1, std::memory_order_acq_rel);
                    }
                    break;
                }
                if (compile_queue.empty()) {
                    if (queue_shutdown) {
                        break;
                    }
                    continue;
                }
                item = std::move(compile_queue.front());
                compile_queue.pop_front();
            }
            {
                struct InflightGuard {
                    PendingCompile& pending;
                    decltype(close_pending_item)& closer;
                    std::atomic<int64_t>& last_act;
                    decltype(elapsed_since_start_ms)& elapsed;
                    std::atomic<uint32_t>& inflight;
                    ~InflightGuard() {
                        closer(pending);
                        last_act.store(elapsed(), std::memory_order_release);
                        inflight.fetch_sub(1, std::memory_order_acq_rel);
                    }
                } inflight_guard{item, close_pending_item, last_activity_ms, elapsed_since_start_ms,
                                 inflight_compiles};
                DaemonCompileResp cresp;
                try {
                    cresp = handler(item.req);
                } catch (const std::exception& ex) {
                    cresp.exit_code = 1;
                    cresp.stderr_bytes =
                        std::string(tool_name) + ": daemon internal error: " + ex.what() + "\n";
                } catch (...) {
                    cresp.exit_code = 1;
                    cresp.stderr_bytes =
                        std::string(tool_name) + ": daemon internal error: unknown exception\n";
                }
                try {
                    const uint64_t served =
                        requests_served.fetch_add(1, std::memory_order_acq_rel) + 1;
                    cresp.requests_served = served;
                    cresp.rss_mib = daemon_current_rss_mib();
                    cresp.cache_entries = cache_count ? cache_count() : 0;
                    if (const auto body = encode_compile_resp(cresp)) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::CompileResp, *body)) {
#ifdef _WIN32
                            if (pipe_write_exact_overlapped(item.pipe, resp_bytes->data(),
                                                            resp_bytes->size(), 30000)) {
                                pipe_wait_client_close_bounded(item.pipe, 500);
                            }
#else
                            (void)fd_write_exact(item.client_fd, resp_bytes->data(),
                                                 resp_bytes->size(), 30000);
#endif
                        }
                    }
                } catch (...) { // NOLINT(bugprone-empty-catch): best-effort reply; InflightGuard
                                // cleans up
                    // Best-effort reply; InflightGuard closes the handle and decrements inflight.
                }
            }
            try {
                if (!g_stop_requested.load(std::memory_order_acquire) && check_rss_guardrail()) {
                    g_stop_requested.store(true, std::memory_order_release);
                    queue_cv.notify_all();
#ifdef _WIN32
                    if (HANDLE ev = g_stop_event.load(std::memory_order_acquire)) {
                        SetEvent(ev);
                    }
#endif
                }
            } catch (...) { // NOLINT(bugprone-empty-catch): best-effort RSS check
            }
        }
    };

    auto stop_and_join_worker = [&](std::thread& worker) {
        std::deque<PendingCompile> leftover;
        {
            const std::lock_guard<std::mutex> lock(queue_mu);
            queue_shutdown = true;
            leftover.swap(compile_queue);
        }
        queue_cv.notify_all();
        for (auto& item : leftover) {
            close_pending_item(item);
            inflight_compiles.fetch_sub(1, std::memory_order_acq_rel);
        }
        if (worker.joinable()) {
            worker.join();
        }
    };
    struct WorkerGuard {
        decltype(stop_and_join_worker)& stop;
        std::thread& worker;
        ~WorkerGuard() {
            try {
                stop(worker);
            } catch (...) { // NOLINT(bugprone-empty-catch): destructor must not throw
            }
        }
    };

#ifdef _WIN32
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!build_owner_only_sd(sd)) {
        std::fprintf(stderr, "%s: daemon: failed to build owner-only security descriptor\n",
                     std::string(tool_name).c_str());
        return 1;
    }
    struct SdGuard {
        PSECURITY_DESCRIPTOR p;
        ~SdGuard() {
            if (p) {
                LocalFree(p);
            }
        }
    } sd_guard{sd};

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    constexpr DWORD kMaxPipeInstances = 16;
    const std::wstring wide_pipe = utf8_to_utf16(endpoint_addr);
    auto create_pipe_instance = [&](bool first) -> HANDLE {
        const DWORD open_mode =
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
        return CreateNamedPipeW(wide_pipe.c_str(), open_mode,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                    PIPE_REJECT_REMOTE_CLIENTS,
                                kMaxPipeInstances, 65536, 65536, 0, &sa);
    };

    HANDLE pipe = create_pipe_instance(true);
    if (pipe == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED || err == ERROR_PIPE_BUSY) {
            // Another daemon already owns this endpoint: exit cleanly.
            return 0;
        }
        std::fprintf(stderr, "%s: daemon: CreateNamedPipeW failed (error %lu)\n",
                     std::string(tool_name).c_str(), static_cast<unsigned long>(err));
        return 1;
    }
    struct PipeGuard {
        HANDLE h;
        ~PipeGuard() {
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    } pipe_guard{pipe};

    HANDLE connect_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!connect_ev || !stop_ev) {
        if (connect_ev) {
            CloseHandle(connect_ev);
        }
        if (stop_ev) {
            CloseHandle(stop_ev);
        }
        return 1;
    }
    g_stop_event.store(stop_ev, std::memory_order_release);
    SetConsoleCtrlHandler(daemon_ctrl_handler, TRUE);
    std::signal(SIGINT, daemon_signal_handler);
    std::signal(SIGTERM, daemon_signal_handler);
    struct WinCleanup {
        HANDLE c, s;
        ~WinCleanup() {
            SetConsoleCtrlHandler(daemon_ctrl_handler, FALSE);
            std::signal(SIGINT, SIG_DFL);
            std::signal(SIGTERM, SIG_DFL);
            g_stop_event.store(nullptr, std::memory_order_release);
            CloseHandle(c);
            CloseHandle(s);
        }
    } win_cleanup{connect_ev, stop_ev};
    // Spawn worker AFTER WinCleanup so exception unwind always joins compile_thread before
    // closing stop_ev/connect_ev or the listening pipe handle.
    std::thread compile_thread(run_compile_worker);
    WorkerGuard worker_guard{stop_and_join_worker, compile_thread};

    bool should_exit = false;
    while (!should_exit && !g_stop_requested.load(std::memory_order_acquire)) {
        ResetEvent(connect_ev);
        OVERLAPPED ov{};
        ov.hEvent = connect_ev;
        bool connected = false;
        if (ConnectNamedPipe(pipe, &ov)) {
            connected = true;
        } else {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = {connect_ev, stop_ev};
                for (;;) {
                    const DWORD rc = WaitForMultipleObjects(2, waits, FALSE, 250);
                    if (rc == WAIT_OBJECT_0) {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != 0;
                        break;
                    }
                    if (rc == WAIT_OBJECT_0 + 1 ||
                        g_stop_requested.load(std::memory_order_acquire)) {
                        CancelIoEx(pipe, &ov);
                        DWORD canceled_n = 0;
                        (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
                        should_exit = true;
                        break;
                    }
                    if (rc == WAIT_TIMEOUT) {
                        if (inflight_compiles.load(std::memory_order_acquire) == 0) {
                            const int64_t now_ms = elapsed_since_start_ms();
                            const int64_t last_ms =
                                last_activity_ms.load(std::memory_order_acquire);
                            if (now_ms >= last_ms &&
                                static_cast<uint64_t>((now_ms - last_ms) / 1000) >=
                                    options.idle_timeout_secs) {
                                CancelIoEx(pipe, &ov);
                                DWORD canceled_n = 0;
                                (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
                                should_exit = true;
                                break;
                            }
                        }
                        continue;
                    }
                    CancelIoEx(pipe, &ov);
                    DWORD canceled_n = 0;
                    (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
                    should_exit = true;
                    break;
                }
            } else {
                break;
            }
        }

        if (!connected || should_exit) {
            break;
        }

        // Reject any client with a mismatched user SID, integrity level RID, or UAC elevation.
        if (!verify_windows_pipe_client_identity(pipe)) {
            DisconnectNamedPipe(pipe);
            continue;
        }

        DaemonFrame req_frame;
        if (read_frame_from_pipe_overlapped(pipe, req_frame, 5000)) {
            if (req_frame.type == DaemonMsgType::StatusReq) {
                if (req_frame.payload.empty()) {
                    if (const auto body = encode_status_resp(make_status())) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StatusResp, *body)) {
                            if (pipe_write_exact_overlapped(pipe, resp_bytes->data(),
                                                            resp_bytes->size(), 5000)) {
                                pipe_wait_client_close_bounded(pipe, 500);
                            }
                        }
                    }
                }
                DisconnectNamedPipe(pipe);
                last_activity_ms.store(elapsed_since_start_ms(), std::memory_order_release);
                continue;
            }
            if (req_frame.type == DaemonMsgType::StopReq) {
                if (req_frame.payload.empty()) {
                    should_exit = true;
                    if (const auto body = encode_stop_resp(true)) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StopResp, *body)) {
                            if (pipe_write_exact_overlapped(pipe, resp_bytes->data(),
                                                            resp_bytes->size(), 5000)) {
                                pipe_wait_client_close_bounded(pipe, 500);
                            }
                        }
                    }
                }
                DisconnectNamedPipe(pipe);
                continue;
            }
            if (req_frame.type == DaemonMsgType::CompileReq) {
                DaemonCompileReq creq;
                bool queued = false;
                if (decode_compile_req(req_frame.payload, creq) &&
                    creq.build_id == options.build_id) {
                    bool under_cap = false;
                    {
                        const std::lock_guard<std::mutex> lock(queue_mu);
                        under_cap = compile_queue.size() < kMaxQueuedCompiles;
                    }
                    if (under_cap) {
                        HANDLE next_pipe = create_pipe_instance(false);
                        if (next_pipe != INVALID_HANDLE_VALUE) {
                            struct NextPipeGuard {
                                HANDLE h;
                                ~NextPipeGuard() {
                                    if (h != INVALID_HANDLE_VALUE) {
                                        CloseHandle(h);
                                    }
                                }
                            } next_pipe_guard{next_pipe};
                            {
                                const std::lock_guard<std::mutex> lock(queue_mu);
                                compile_queue.push_back(PendingCompile{pipe, std::move(creq)});
                                last_activity_ms.store(elapsed_since_start_ms(),
                                                       std::memory_order_release);
                                inflight_compiles.fetch_add(1, std::memory_order_acq_rel);
                            }
                            queue_cv.notify_one();
                            pipe = next_pipe_guard.h;
                            next_pipe_guard.h = INVALID_HANDLE_VALUE;
                            pipe_guard.h = pipe;
                            queued = true;
                        }
                    }
                }
                if (!queued) {
                    DisconnectNamedPipe(pipe);
                }
                continue;
            }
        }
        DisconnectNamedPipe(pipe);
    }
    // Close the listening pipe handle before joining compile_thread so the endpoint disappears
    // promptly on StopReq.
    if (pipe_guard.h != INVALID_HANDLE_VALUE) {
        CloseHandle(pipe_guard.h);
        pipe_guard.h = INVALID_HANDLE_VALUE;
    }
    stop_and_join_worker(compile_thread);
    if (on_evict) {
        on_evict();
    }
    return 0;
#else
    const fs::path sock_path(endpoint_addr);
    if (!ensure_secure_socket_dir(sock_path.parent_path())) {
        std::fprintf(stderr, "%s: daemon: cannot secure socket directory %s\n",
                     std::string(tool_name).c_str(), sock_path.parent_path().c_str());
        return 1;
    }
    struct sockaddr_un addr{};
    if (endpoint_addr.size() >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "%s: daemon: socket path exceeds sun_path limit\n",
                     std::string(tool_name).c_str());
        return 1;
    }

    // Exclusive lockfile guarantees single daemon instance per endpoint and safe stale unlink.
    const fs::path lock_path = sock_path.string() + ".lock";
    const int lock_fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0) {
        return 1;
    }
    struct LockGuard {
        int fd;
        ~LockGuard() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } lock_guard{lock_fd};
    if (::flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        // Another daemon already holds this endpoint: exit cleanly.
        return 0;
    }

    {
        struct stat existing{};
        if (::lstat(endpoint_addr.c_str(), &existing) == 0) {
            if (!S_ISSOCK(existing.st_mode)) {
                return 1;
            }
            if (::unlink(endpoint_addr.c_str()) != 0) {
                return 1;
            }
        } else if (errno != ENOENT) {
            return 1;
        }
    }
    const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        return 1;
    }
    struct ListenGuard {
        int fd;
        std::string path;
        ~ListenGuard() {
            if (fd >= 0) {
                ::close(fd);
            }
            if (!path.empty()) {
                ::unlink(path.c_str());
            }
        }
    } listen_guard{listen_fd, endpoint_addr};

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, endpoint_addr.data(), endpoint_addr.size() + 1);
    const mode_t old_umask = ::umask(0077);
    const int bind_rc = ::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    ::umask(old_umask);
    if (bind_rc != 0) {
        return 1;
    }
    if (::chmod(endpoint_addr.c_str(), 0600) != 0 || ::listen(listen_fd, 16) != 0) {
        return 1;
    }

    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = daemon_signal_handler;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    // Spawn worker AFTER LockGuard and ListenGuard so exception unwind always joins
    // compile_thread before unlinking the socket or unlocking the lockfile.
    std::thread compile_thread(run_compile_worker);
    WorkerGuard worker_guard{stop_and_join_worker, compile_thread};

    bool should_exit = false;
    while (!should_exit && !g_stop_requested.load(std::memory_order_acquire)) {
        struct pollfd pfd{};
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        const int prc = ::poll(&pfd, 1, 250);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (prc == 0) {
            if (inflight_compiles.load(std::memory_order_acquire) == 0) {
                const int64_t now_ms = elapsed_since_start_ms();
                const int64_t last_ms = last_activity_ms.load(std::memory_order_acquire);
                if (now_ms >= last_ms &&
                    static_cast<uint64_t>((now_ms - last_ms) / 1000) >= options.idle_timeout_secs) {
                    break;
                }
            }
            continue;
        }
        int client_fd = -1;
#ifdef __linux__
        client_fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
#else
        client_fd = ::accept(listen_fd, nullptr, nullptr);
        if (client_fd >= 0) {
            (void)::fcntl(client_fd, F_SETFD, FD_CLOEXEC);
        }
#endif
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            break;
        }
        struct ClientGuard {
            int fd;
            ~ClientGuard() {
                if (fd >= 0) {
                    ::close(fd);
                }
            }
        } client_guard{client_fd};

        // Strictly verify peer UID matches current user before reading a single byte.
        if (!verify_peer_uid(client_fd)) {
            continue;
        }
#ifdef SO_NOSIGPIPE
        {
            const int one = 1;
            (void)::setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        }
#endif
        DaemonFrame req_frame;
        if (read_frame_from_fd(client_fd, req_frame, 5000)) {
            if (req_frame.type == DaemonMsgType::StatusReq) {
                if (req_frame.payload.empty()) {
                    if (const auto body = encode_status_resp(make_status())) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StatusResp, *body)) {
                            (void)fd_write_exact(client_fd, resp_bytes->data(), resp_bytes->size(),
                                                 5000);
                        }
                    }
                }
                last_activity_ms.store(elapsed_since_start_ms(), std::memory_order_release);
                continue;
            }
            if (req_frame.type == DaemonMsgType::StopReq) {
                if (req_frame.payload.empty()) {
                    should_exit = true;
                    if (const auto body = encode_stop_resp(true)) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StopResp, *body)) {
                            (void)fd_write_exact(client_fd, resp_bytes->data(), resp_bytes->size(),
                                                 5000);
                        }
                    }
                }
                continue;
            }
            if (req_frame.type == DaemonMsgType::CompileReq) {
                DaemonCompileReq creq;
                if (decode_compile_req(req_frame.payload, creq) &&
                    creq.build_id == options.build_id) {
                    bool queued = false;
                    {
                        const std::lock_guard<std::mutex> lock(queue_mu);
                        if (compile_queue.size() < kMaxQueuedCompiles) {
                            compile_queue.push_back(PendingCompile{client_fd, std::move(creq)});
                            last_activity_ms.store(elapsed_since_start_ms(),
                                                   std::memory_order_release);
                            inflight_compiles.fetch_add(1, std::memory_order_acq_rel);
                            client_guard.fd = -1; // transferred to compile_thread
                            queued = true;
                        }
                    }
                    if (queued) {
                        queue_cv.notify_one();
                    }
                }
                continue;
            }
        }
    }
    // Unlink and close listening socket before joining compile_thread so status sees stopped
    // immediately.
    if (listen_guard.fd >= 0) {
        ::close(listen_guard.fd);
        listen_guard.fd = -1;
    }
    if (!listen_guard.path.empty()) {
        ::unlink(listen_guard.path.c_str());
        listen_guard.path.clear();
    }
    stop_and_join_worker(compile_thread);
    if (on_evict) {
        on_evict();
    }
    return 0;
#endif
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
