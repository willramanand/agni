#include "Daemon.hpp"
#include "daemon/Transport.hpp"
#include "daemon/WireProtocol.hpp"

#include "base/Hash.hpp"
#include "NativeTools.hpp"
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

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{

std::atomic<bool> g_IsServerProcess{false};

using DaemonInternal::AsciiIequals;
using DaemonInternal::AsciiIstartsWith;
using DaemonInternal::CurrentUserIdentity;
#ifdef _WIN32
using DaemonInternal::QueryProcessIdentity;
using DaemonInternal::Utf16ToUtf8;
using DaemonInternal::WindowsProcessIdentity;
#endif

auto ParseU64Env(std::string_view text) -> std::optional<uint64_t>
{
    if (text.empty() || text.size() > 20)
    {
        return std::nullopt;
    }
    uint64_t val = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), val);
    if (k_Ec != std::errc{} || k_Ptr != text.data() + text.size())
    {
        return std::nullopt;
    }
    return val;
}

auto CanonicalEnvLookupKey(std::string_view key) -> std::string
{
    std::string out(key);
#ifdef _WIN32
    for (char& c : out)
    {
        if (c >= 'a' && c <= 'z')
        {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
#endif
    return out;
}

} // namespace

// --- Endpoint & environment policy ---

auto DaemonEndpointKeyForIdentity(std::string_view buildId, const Fs::path& compilerExe, std::string_view userIdentity,
                                  uint32_t integrityRid, bool elevated, uint32_t poolSlot) -> std::string
{
    std::error_code ec;
    const Fs::path k_Canonical = Fs::weakly_canonical(compilerExe, ec);
    const std::string k_ExeStr = (ec ? compilerExe : k_Canonical).generic_string();
    const auto k_IdEnv = TryAgniEnv("DAEMON_ID");
    const std::string k_IdOverride = (k_IdEnv && *k_IdEnv) ? **k_IdEnv : std::string{};
    const auto k_SockEnv = TryAgniEnv("DAEMON_SOCKET");
    const std::string k_SockOverride = (k_SockEnv && *k_SockEnv) ? **k_SockEnv : std::string{};

    Hasher h;
    // These libraries are loaded once per process. Keep a request for a different
    // native toolchain out of a running worker with an older in-process LLVM.
    h.Update("agni-daemon-endpoint-3\n");
    const auto k_Native = NativeTools::LoadedIdentity();
    h.Update(std::to_string(k_Native.size())).Update(":").Update(k_Native).Update("\n");
    h.Update(std::to_string(buildId.size())).Update(":").Update(buildId).Update("\n");
    h.Update(std::to_string(k_ExeStr.size())).Update(":").Update(k_ExeStr).Update("\n");
    h.Update(std::to_string(userIdentity.size())).Update(":").Update(userIdentity).Update("\n");
    h.Update("il:").Update(std::to_string(integrityRid)).Update("\n");
    h.Update("elev:").Update(elevated ? "1\n" : "0\n");
    h.Update(std::to_string(k_IdOverride.size())).Update(":").Update(k_IdOverride).Update("\n");
    h.Update(std::to_string(k_SockOverride.size())).Update(":").Update(k_SockOverride).Update("\n");
    if (poolSlot > 0)
    {
        h.Update("pool:").Update(std::to_string(poolSlot)).Update("\n");
    }
    return h.GetHexDigest().substr(0, 32);
}

auto DaemonEndpointKey(std::string_view buildId, const Fs::path& compilerExe, uint32_t poolSlot) -> std::string
{
    const std::string k_User = CurrentUserIdentity();
    uint32_t integrityRid = 0;
    bool elevated = false;
#ifdef _WIN32
    WindowsProcessIdentity selfId;
    if (QueryProcessIdentity(GetCurrentProcess(), selfId))
    {
        integrityRid = static_cast<uint32_t>(selfId.m_IntegrityRid);
        elevated = selfId.m_Elevated;
    }
#endif
    return DaemonEndpointKeyForIdentity(buildId, compilerExe, k_User, integrityRid, elevated, poolSlot);
}

auto DaemonEndpointAddress(std::string_view buildId, const Fs::path& compilerExe, uint32_t poolSlot) -> std::string
{
    const auto k_SockEnv = TryAgniEnv("DAEMON_SOCKET");
    const std::optional<std::string> k_SockOverride = k_SockEnv ? *k_SockEnv : std::nullopt;
#ifdef _WIN32
    if (k_SockOverride && !k_SockOverride->empty() && k_SockOverride->starts_with(R"(\\.\pipe\)"))
    {
        if (poolSlot > 0)
        {
            return *k_SockOverride + "-pool-" + std::to_string(poolSlot);
        }
        return *k_SockOverride;
    }
    return std::string(R"(\\.\pipe\agni-daemon-)") + DaemonEndpointKey(buildId, compilerExe, poolSlot);
#else
    if (sock_override && !sock_override->empty())
    {
        const Fs::path p(*sock_override);
        if (p.is_absolute())
        {
            if (pool_slot > 0)
            {
                return p.string() + ".pool-" + std::to_string(pool_slot);
            }
            return p.string();
        }
    }
    Fs::path base;
    if (const auto xdg = TryEnvironmentValue("XDG_RUNTIME_DIR"); xdg && *xdg && !(*xdg)->empty())
    {
        const Fs::path xdg_path(**xdg);
        if (xdg_path.is_absolute())
        {
            base = xdg_path / "agni";
        }
    }
    if (base.empty())
    {
        if (const auto home = TryEnvironmentValue("HOME"); home && *home && !(*home)->empty())
        {
            const Fs::path home_path(**home);
            if (home_path.is_absolute())
            {
                base = home_path / ".cache" / "agni";
            }
        }
    }
    if (base.empty())
    {
        return {};
    }
    return (base / ("daemon-" + daemon_endpoint_key(build_id, compiler_exe, pool_slot) + ".sock")).string();
#endif
}

auto DaemonEnvEnabled() -> std::optional<bool>
{
    const auto k_Val = TryAgniEnv("DAEMON");
    if (!k_Val || !*k_Val || (*k_Val)->empty())
    {
        return std::nullopt;
    }
    if (AsciiIequals(**k_Val, "1") || AsciiIequals(**k_Val, "on") || AsciiIequals(**k_Val, "auto") ||
        AsciiIequals(**k_Val, "true"))
    {
        return true;
    }
    if (AsciiIequals(**k_Val, "0") || AsciiIequals(**k_Val, "off") || AsciiIequals(**k_Val, "false"))
    {
        return false;
    }
    return std::nullopt;
}

auto ResolveDaemonIdleSecs(std::optional<uint64_t> flagOverride) -> uint64_t
{
    if (flagOverride)
    {
        return std::clamp<uint64_t>(*flagOverride, 1, 86400);
    }
    if (const auto k_Env = TryAgniEnv("DAEMON_IDLE_SECS"); k_Env && *k_Env && !(*k_Env)->empty())
    {
        if (const auto k_Parsed = ParseU64Env(**k_Env))
        {
            return std::clamp<uint64_t>(*k_Parsed, 1, 86400);
        }
    }
    return k_DaemonDefaultIdleSecs;
}

auto ResolveDaemonMaxRssMib(std::optional<uint64_t> flagOverride) -> uint64_t
{
    if (flagOverride)
    {
        return std::clamp<uint64_t>(*flagOverride, 64, 65536);
    }
    if (const auto k_Env = TryAgniEnv("DAEMON_MAX_RSS_MIB"); k_Env && *k_Env && !(*k_Env)->empty())
    {
        if (const auto k_Parsed = ParseU64Env(**k_Env))
        {
            return std::clamp<uint64_t>(*k_Parsed, 64, 65536);
        }
    }
    return k_DaemonDefaultMaxRssMib;
}

auto ResolveDaemonMaxWorkers() -> uint32_t
{
    if (const auto k_Env = TryAgniEnv("DAEMON_MAX_WORKERS"); k_Env && *k_Env && !(*k_Env)->empty())
    {
        if (const auto k_Parsed = ParseU64Env(**k_Env))
        {
            return static_cast<uint32_t>(std::clamp<uint64_t>(*k_Parsed, 1, k_DaemonMaxPoolWorkers));
        }
    }
    return k_DaemonMaxPoolWorkers;
}

auto DaemonShouldBypass(int argc, const char* const* argv) -> bool
{
    if (argc < 2)
    {
        return true;
    }
    // Check environment overrides that require direct execution / fault injection / verification.
    if (const auto k_NoInc = TryAgniEnv("NO_INCREMENTAL");
        k_NoInc && *k_NoInc && !(*k_NoInc)->empty() && **k_NoInc != "0")
    {
        return true;
    }
    if (const auto k_Verify = TryAgniEnv("VERIFY_INCREMENTAL");
        k_Verify && *k_Verify && !(*k_Verify)->empty() && **k_Verify != "0")
    {
        return true;
    }
    // Bypass whenever any AGNI_INTERNAL_* env var is set EXCEPT an explicit
    // safe allowlist so `static const` latched fault/limit hooks can never poison the daemon.
    auto const k_IsSafeInternalVar = [](std::string_view key)
    {
        return AsciiIequals(key, "AGNI_INTERNAL_VENDOR_ROOT") || AsciiIequals(key, "AGNI_INTERNAL_NOOP_CHECKED") ||
               AsciiIequals(key, "AGNI_INTERNAL_TIMINGS_ORIGIN");
    };
    bool hasUnsafeInternal = false;
#ifdef _WIN32
    if (LPWCH block = GetEnvironmentStringsW())
    {
        for (const wchar_t* cur = block; *cur != L'\0';)
        {
            const size_t k_Len = std::wcslen(cur);
            const std::wstring_view k_Entry(cur, k_Len);
            cur += k_Len + 1;
            if (k_Entry.empty() || k_Entry[0] == L'=')
            {
                continue;
            }
            const size_t k_Eq = k_Entry.find(L'=');
            if (k_Eq == std::wstring_view::npos || k_Eq == 0)
            {
                continue;
            }
            const std::string k_Key = Utf16ToUtf8(k_Entry.substr(0, k_Eq));
            if (AsciiIstartsWith(k_Key, "AGNI_INTERNAL_") && !k_IsSafeInternalVar(k_Key))
            {
                const std::wstring_view k_Val = k_Entry.substr(k_Eq + 1);
                if (!k_Val.empty())
                {
                    hasUnsafeInternal = true;
                    break;
                }
            }
        }
        FreeEnvironmentStringsW(block);
    }
#else
    if (environ)
    {
        for (char** cur = environ; *cur != nullptr; ++cur)
        {
            const std::string_view entry(*cur);
            const size_t eq = entry.find('=');
            if (eq == std::string_view::npos || eq == 0)
            {
                continue;
            }
            const std::string_view key = entry.substr(0, eq);
            if (AsciiIstartsWith(key, "AGNI_INTERNAL_") && !is_safe_internal_var(key))
            {
                if (eq + 1 < entry.size())
                {
                    has_unsafe_internal = true;
                    break;
                }
            }
        }
    }
#endif
    if (hasUnsafeInternal)
    {
        return true;
    }

    const std::string_view k_Cmd = argv[1];
    if (k_Cmd == "help" || k_Cmd == "--help" || k_Cmd == "-h" || k_Cmd == "--version" || k_Cmd == "capabilities" ||
        k_Cmd == "run" || k_Cmd == "doc" || k_Cmd == "--lsp" || k_Cmd == "--daemon-serve" ||
        k_Cmd == "--daemon-status" || k_Cmd == "--daemon-stop")
    {
        return true;
    }
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg == "--no-daemon" || k_Arg == "--no-incremental" || k_Arg == "--verify-incremental" ||
            k_Arg == "--daemon-serve" || k_Arg == "--daemon-status" || k_Arg == "--daemon-stop" || k_Arg == "--help" ||
            k_Arg == "-h" || k_Arg == "--version" || k_Arg == "--emit-llvm" || k_Arg == "--lsp" || k_Arg == "-" ||
            k_Arg.starts_with("--dump-"))
        {
            return true;
        }
    }
    return false;
}

auto DaemonShouldBypass(const std::vector<std::string>& argv) -> bool
{
    std::vector<const char*> ptrs;
    ptrs.reserve(argv.size());
    for (const auto& a : argv)
    {
        ptrs.push_back(a.c_str());
    }
    return DaemonShouldBypass(static_cast<int>(ptrs.size()), ptrs.data());
}

auto IsDaemonForwardedEnvKey(std::string_view key) -> bool
{
    if (key.empty())
    {
        return false;
    }
    if (AsciiIstartsWith(key, "AGNI_"))
    {
        // Never forward daemon transport/toggle vars that could recurse or confuse endpoint state.
        return !(AsciiIequals(key, "AGNI_DAEMON") || AsciiIequals(key, "AGNI_DAEMON_ID") ||
                 AsciiIequals(key, "AGNI_DAEMON_SOCKET") || AsciiIequals(key, "AGNI_DAEMON_IDLE_SECS") ||
                 AsciiIequals(key, "AGNI_DAEMON_MAX_RSS_MIB") || AsciiIequals(key, "AGNI_DAEMON_MAX_WORKERS"));
    }
    static constexpr std::string_view k_Allowed[] = {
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
    for (const auto k_Allowed : k_Allowed)
    {
        if (AsciiIequals(key, k_Allowed))
        {
            return true;
        }
    }
    return false;
}

auto CollectDaemonClientEnv() -> std::vector<std::pair<std::string, std::string>>
{
    std::vector<std::pair<std::string, std::string>> env;
#ifdef _WIN32
    LPWCH block = GetEnvironmentStringsW();
    if (!block)
    {
        return env;
    }
    for (const wchar_t* cur = block; *cur != L'\0';)
    {
        const size_t k_Len = std::wcslen(cur);
        const std::wstring_view k_Entry(cur, k_Len);
        cur += k_Len + 1;
        // Skip Windows per-drive hidden vars like `=C:=...`
        if (k_Entry.empty() || k_Entry[0] == L'=')
        {
            continue;
        }
        const size_t k_Eq = k_Entry.find(L'=');
        if (k_Eq == std::wstring_view::npos || k_Eq == 0)
        {
            continue;
        }
        std::string key = Utf16ToUtf8(k_Entry.substr(0, k_Eq));
        if (!IsDaemonForwardedEnvKey(key))
        {
            continue;
        }
        std::string val = Utf16ToUtf8(k_Entry.substr(k_Eq + 1));
        env.emplace_back(std::move(key), std::move(val));
        if (env.size() >= k_DaemonMaxEnvCount)
        {
            break;
        }
    }
    FreeEnvironmentStringsW(block);
#else
    if (environ)
    {
        for (char** cur = environ; *cur != nullptr; ++cur)
        {
            const std::string_view entry(*cur);
            const size_t eq = entry.find('=');
            if (eq == std::string_view::npos || eq == 0)
            {
                continue;
            }
            const std::string_view key = entry.substr(0, eq);
            if (!is_daemon_forwarded_env_key(key))
            {
                continue;
            }
            env.emplace_back(std::string(key), std::string(entry.substr(eq + 1)));
            if (env.size() >= daemon_max_env_count)
            {
                break;
            }
        }
    }
#endif
    return env;
}

auto BuildDaemonCompileReq(int argc, const char* const* argv) -> DaemonCompileReq
{
    std::vector<std::string> vec;
    vec.reserve(static_cast<size_t>(std::max(argc, 0)));
    for (int i = 0; i < argc; ++i)
    {
        vec.emplace_back(argv[i] ? argv[i] : "");
    }
    return BuildDaemonCompileReq(vec, {}, false);
}

auto BuildDaemonCompileReq(const std::vector<std::string>& argv,
                           const std::vector<std::pair<std::string, std::string>>& envOverrides, bool captureStdio)
    -> DaemonCompileReq
{
    DaemonCompileReq req;
    std::error_code ec;
    req.m_Cwd = Fs::current_path(ec).string();
    req.m_Argv.reserve(argv.size());
    for (size_t i = 0; i < argv.size(); ++i)
    {
        if (i > 0 && argv[i] == "--daemon")
        {
            continue;
        }
        req.m_Argv.push_back(argv[i]);
    }
    req.m_Env = CollectDaemonClientEnv();
    if (!envOverrides.empty())
    {
        std::unordered_map<std::string, size_t> indexByKey;
        indexByKey.reserve(req.m_Env.size() + envOverrides.size());
        for (size_t i = 0; i < req.m_Env.size(); ++i)
        {
            indexByKey[CanonicalEnvLookupKey(req.m_Env[i].first)] = i;
        }
        for (const auto& [k_K, k_V] : envOverrides)
        {
            if (!IsDaemonForwardedEnvKey(k_K))
            {
                continue;
            }
            const std::string k_Canon = CanonicalEnvLookupKey(k_K);
            if (const auto k_It = indexByKey.find(k_Canon); k_It != indexByKey.end())
            {
                req.m_Env[k_It->second].first = k_K;
                req.m_Env[k_It->second].second = k_V;
            }
            else if (req.m_Env.size() < k_DaemonMaxEnvCount)
            {
                indexByKey.emplace(k_Canon, req.m_Env.size());
                req.m_Env.emplace_back(k_K, k_V);
            }
        }
    }
    if (captureStdio)
    {
        req.m_StdinTty = false;
        req.m_StdoutTty = false;
        req.m_StderrTty = false;
    }
    else
    {
#ifdef _WIN32
        auto const k_IsConsole = [](DWORD stdHandle)
        {
            const HANDLE k_H = GetStdHandle(stdHandle);
            DWORD mode = 0;
            return k_H && k_H != INVALID_HANDLE_VALUE && GetConsoleMode(k_H, &mode) != 0;
        };
        req.m_StdinTty = k_IsConsole(STD_INPUT_HANDLE);
        req.m_StdoutTty = k_IsConsole(STD_OUTPUT_HANDLE);
        req.m_StderrTty = k_IsConsole(STD_ERROR_HANDLE);
#else
        req.stdin_tty = ::isatty(0) != 0;
        req.stdout_tty = ::isatty(1) != 0;
        req.stderr_tty = ::isatty(2) != 0;
#endif
    }
    return req;
}

auto DaemonCurrentRssMib() -> uint64_t
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
    {
        return static_cast<uint64_t>(pmc.WorkingSetSize) / (1024ULL * 1024ULL);
    }
    return 0;
#elif defined(__linux__)
    std::ifstream in("/proc/self/statm");
    uint64_t size_pages = 0, rss_pages = 0;
    if (in >> size_pages >> rss_pages)
    {
        const long page_size = ::sysconf(_SC_PAGESIZE);
        if (page_size > 0)
        {
            return (rss_pages * static_cast<uint64_t>(page_size)) / (1024ULL * 1024ULL);
        }
    }
    return 0;
#else
    struct rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0)
    {
#if defined(__APPLE__)
        return static_cast<uint64_t>(ru.ru_maxrss) / (1024ULL * 1024ULL);
#else
        return static_cast<uint64_t>(ru.ru_maxrss) / 1024ULL;
#endif
    }
    return 0;
#endif
}

auto DaemonIsServerProcess() noexcept -> bool
{
    return g_IsServerProcess.load(std::memory_order_acquire);
}

void DaemonSetServerProcess(bool value) noexcept
{
    g_IsServerProcess.store(value, std::memory_order_release);
}

} // namespace Agni
