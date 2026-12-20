#include "daemon.hpp"
#include "daemon/Transport.hpp"
#include "daemon/WireProtocol.hpp"

#include "base/Hash.hpp"
#include "native_tools.hpp"
#include "platform/Environment.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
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
#include <psapi.h>
#else
#include <sys/resource.h>
#include <unistd.h>
extern char** environ;
#endif

namespace Agni {
namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_is_server_process{false};

using daemon_internal::ascii_iequals;
using daemon_internal::ascii_istarts_with;
using daemon_internal::current_user_identity;
#ifdef _WIN32
using daemon_internal::query_process_identity;
using daemon_internal::utf16_to_utf8;
using daemon_internal::WindowsProcessIdentity;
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

// --- Endpoint & environment policy ---

std::string daemon_endpoint_key_for_identity(std::string_view build_id,
                                             const fs::path& compiler_exe,
                                             std::string_view user_identity, uint32_t integrity_rid,
                                             bool elevated, uint32_t pool_slot) {
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(compiler_exe, ec);
    const std::string exe_str = (ec ? compiler_exe : canonical).generic_string();
    const auto id_env = TryAgniEnv("DAEMON_ID");
    const std::string id_override = (id_env && *id_env) ? **id_env : std::string{};
    const auto sock_env = TryAgniEnv("DAEMON_SOCKET");
    const std::string sock_override = (sock_env && *sock_env) ? **sock_env : std::string{};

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
    const auto sock_env = TryAgniEnv("DAEMON_SOCKET");
    const std::optional<std::string> sock_override = sock_env ? *sock_env : std::nullopt;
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
    if (const auto xdg = TryEnvironmentValue("XDG_RUNTIME_DIR");
        xdg && *xdg && !(*xdg)->empty()) {
        const fs::path xdg_path(**xdg);
        if (xdg_path.is_absolute()) {
            base = xdg_path / "agni";
        }
    }
    if (base.empty()) {
        if (const auto home = TryEnvironmentValue("HOME"); home && *home && !(*home)->empty()) {
            const fs::path home_path(**home);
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
    const auto val = TryAgniEnv("DAEMON");
    if (!val || !*val || (*val)->empty()) {
        return std::nullopt;
    }
    if (ascii_iequals(**val, "1") || ascii_iequals(**val, "on") || ascii_iequals(**val, "auto") ||
        ascii_iequals(**val, "true")) {
        return true;
    }
    if (ascii_iequals(**val, "0") || ascii_iequals(**val, "off") || ascii_iequals(**val, "false")) {
        return false;
    }
    return std::nullopt;
}

uint64_t resolve_daemon_idle_secs(std::optional<uint64_t> flag_override) {
    if (flag_override) {
        return std::clamp<uint64_t>(*flag_override, 1, 86400);
    }
    if (const auto env = TryAgniEnv("DAEMON_IDLE_SECS"); env && *env && !(*env)->empty()) {
        if (const auto parsed = parse_u64_env(**env)) {
            return std::clamp<uint64_t>(*parsed, 1, 86400);
        }
    }
    return daemon_default_idle_secs;
}

uint64_t resolve_daemon_max_rss_mib(std::optional<uint64_t> flag_override) {
    if (flag_override) {
        return std::clamp<uint64_t>(*flag_override, 64, 65536);
    }
    if (const auto env = TryAgniEnv("DAEMON_MAX_RSS_MIB"); env && *env && !(*env)->empty()) {
        if (const auto parsed = parse_u64_env(**env)) {
            return std::clamp<uint64_t>(*parsed, 64, 65536);
        }
    }
    return daemon_default_max_rss_mib;
}

uint32_t resolve_daemon_max_workers() {
    if (const auto env = TryAgniEnv("DAEMON_MAX_WORKERS"); env && *env && !(*env)->empty()) {
        if (const auto parsed = parse_u64_env(**env)) {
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
    if (const auto no_inc = TryAgniEnv("NO_INCREMENTAL");
        no_inc && *no_inc && !(*no_inc)->empty() && **no_inc != "0") {
        return true;
    }
    if (const auto verify = TryAgniEnv("VERIFY_INCREMENTAL");
        verify && *verify && !(*verify)->empty() && **verify != "0") {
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

} // namespace Agni
