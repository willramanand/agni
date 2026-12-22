#include "Upgrade.hpp"

#include "config.hpp"
#include "DiagnosticRender.hpp"
#include "GitSource.hpp"
#include "package/Error.hpp"
#include "package/registry/HttpClient.hpp"
#include "package/registry/NativeHttp.hpp"
#include "platform/Environment.hpp"
#include "platform/Subprocess.hpp"
#include "platform/VendorCatalog.hpp"
#include "protocol/Json.hpp"
#include "support/ToolName.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{

constexpr std::string_view k_DefaultUpgradeRepo = "willramanand/agni";
constexpr std::string_view k_DefaultGithubApiUrl = "https://api.github.com";
constexpr size_t k_MaxUpgradeUrlBytes = 2048;
constexpr size_t k_MaxApiResponseBytes = size_t{4} * 1024 * 1024;
constexpr size_t k_MaxChecksumFileBytes = size_t{1} * 1024 * 1024;
constexpr size_t k_MaxArchiveDownloadBytes = size_t{512} * 1024 * 1024;
constexpr size_t k_MaxArchiveEntries = 32768;
constexpr unsigned k_UpgradeHttpTimeoutMs = 300 * 1000;
constexpr int k_MaxUpgradeHttpAttempts = 3;
constexpr int64_t k_MaxUpgradeRetryAfterSecs = 60;
constexpr int64_t k_BaseUpgradeBackoffMs = 200;
constexpr int64_t k_MaxUpgradeMetaMaxAgeSecs = 3600;

auto MakeError(const std::string& code, const std::string& message) -> std::unexpected<Error>
{
    return std::unexpected(Error(code, message));
}

auto AsciiLower(std::string_view s) -> std::string
{
    std::string out(s);
    for (char& c : out)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

auto TrimCopy(std::string_view sv) -> std::string
{
    size_t b = 0;
    while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n'))
    {
        ++b;
    }
    size_t e = sv.size();
    while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n'))
    {
        --e;
    }
    return std::string(sv.substr(b, e - b));
}

auto Shown(std::string_view text) -> std::string
{
    std::string out(text.substr(0, 256));
    std::replace_if(
        out.begin(), out.end(),
        [](char c)
        {
            const auto k_B = static_cast<unsigned char>(c);
            return c != '\n' && (k_B < 0x20 || k_B >= 0x7f);
        },
        '?');
    return out;
}

auto IsHex64(std::string_view text) -> bool
{
    return text.size() == 64 && std::all_of(text.begin(), text.end(),
                                            [](char c)
                                            {
                                                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                                                       (c >= 'A' && c <= 'F');
                                            });
}

auto NextNonce() -> uint64_t
{
    std::random_device rd;
    return (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
}

auto AbsEnvPath(const char* name) -> std::optional<Fs::path>
{
    const auto k_V = TryEnvironmentValue(name);
    if (!k_V || !*k_V || (*k_V)->empty())
    {
        return std::nullopt;
    }
    Fs::path p(**k_V);
    return p.is_absolute() ? std::optional<Fs::path>(p) : std::nullopt;
}

auto AbsAgniEnvPath(const char* suffix) -> std::optional<Fs::path>
{
    const auto k_V = TryAgniEnv(suffix);
    if (!k_V || !*k_V || (*k_V)->empty())
    {
        return std::nullopt;
    }
    Fs::path p(**k_V);
    return p.is_absolute() ? std::optional<Fs::path>(p) : std::nullopt;
}

auto IsLoopbackHttp(std::string_view rest) -> bool
{
    const auto k_Slash = rest.find('/');
    const std::string_view k_Authority = k_Slash == std::string_view::npos ? rest : rest.substr(0, k_Slash);
    if (k_Authority.empty())
    {
        return false;
    }
    if (k_Authority.front() == '[')
    {
        const auto k_Close = k_Authority.find(']');
        if (k_Close == std::string_view::npos)
        {
            return false;
        }
        const std::string k_Host = AsciiLower(k_Authority.substr(0, k_Close + 1));
        const std::string_view k_Tail = k_Authority.substr(k_Close + 1);
        if (k_Host != "[::1]")
        {
            return false;
        }
        if (k_Tail.empty())
        {
            return true;
        }
        if (k_Tail.front() != ':' || k_Tail.size() == 1)
        {
            return false;
        }
        return std::all_of(k_Tail.begin() + 1, k_Tail.end(),
                           [](char c)
                           {
                               return c >= '0' && c <= '9';
                           });
    }
    const auto k_Colon = k_Authority.rfind(':');
    const std::string k_Host =
        AsciiLower(k_Colon == std::string_view::npos ? k_Authority : k_Authority.substr(0, k_Colon));
    if (k_Host != "127.0.0.1" && k_Host != "localhost")
    {
        return false;
    }
    if (k_Colon == std::string_view::npos)
    {
        return true;
    }
    const std::string_view k_Port = k_Authority.substr(k_Colon + 1);
    return !k_Port.empty() && std::all_of(k_Port.begin(), k_Port.end(),
                                          [](char c)
                                          {
                                              return c >= '0' && c <= '9';
                                          });
}

auto ValidUpgradeUrl(std::string_view url, bool allowLoopbackHttp) -> bool
{
    if (url.empty() || url.size() > k_MaxUpgradeUrlBytes)
    {
        return false;
    }
    for (char const k_C : url)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B <= 0x20 || k_B >= 0x7f || k_C == '\\' || k_C == '@' || k_C == '#' ||
            ((k_C == '[' || k_C == ']') && !url.starts_with("http://[")))
        {
            return false;
        }
    }
    if (url.starts_with("https://"))
    {
        const auto k_Rest = url.substr(8);
        const auto k_Slash = k_Rest.find('/');
        const auto k_Host = k_Slash == std::string_view::npos ? k_Rest : k_Rest.substr(0, k_Slash);
        return !k_Host.empty() && k_Host.front() != '.' && k_Host.front() != ':';
    }
    if (allowLoopbackHttp && url.starts_with("http://"))
    {
        return IsLoopbackHttp(url.substr(7));
    }
    return false;
}

auto StripTrailingSlashes(std::string_view url) -> std::string
{
    std::string out(url);
    while (out.size() > 8 && out.back() == '/')
    {
        out.pop_back();
    }
    return out;
}

auto ValidRepoSlug(std::string_view repo) -> bool
{
    if (repo.empty() || repo.size() > 256)
    {
        return false;
    }
    const auto k_Slash = repo.find('/');
    if (k_Slash == std::string_view::npos || repo.find('/', k_Slash + 1) != std::string_view::npos)
    {
        return false;
    }
    const auto k_Owner = repo.substr(0, k_Slash);
    const auto k_Name = repo.substr(k_Slash + 1);
    auto const k_ValidPart = [](std::string_view part)
    {
        if (part.empty() || part == "." || part == "..")
        {
            return false;
        }
        for (char const k_C : part)
        {
            if ((k_C < 'a' || k_C > 'z') && (k_C < 'A' || k_C > 'Z') && (k_C < '0' || k_C > '9') && k_C != '-' &&
                k_C != '_' && k_C != '.')
            {
                return false;
            }
        }
        return true;
    };
    return k_ValidPart(k_Owner) && k_ValidPart(k_Name);
}

auto StripLeadingV(std::string_view ver) -> std::string
{
    if (!ver.empty() && (ver.front() == 'v' || ver.front() == 'V'))
    {
        ver.remove_prefix(1);
    }
    return std::string(ver);
}

auto NormalizeCurrentVersion(std::string_view raw) -> std::string
{
    std::string v = StripLeadingV(raw);
    constexpr std::string_view k_Suffix = "-prototype";
    if (v.ends_with(k_Suffix))
    {
        v.resize(v.size() - k_Suffix.size());
    }
    return v;
}

auto PlatformSlug() -> std::string_view
{
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "windows-arm64";
#else
    return "windows-x64";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
    return "macos-arm64";
#else
    return "macos-x64";
#endif
#elif defined(__linux__)
#if defined(__aarch64__)
    return "linux-arm64";
#else
    return "linux-x64";
#endif
#else
    return "unknown";
#endif
}

auto PlatformArchiveExt() -> std::string_view
{
#ifdef _WIN32
    return ".zip";
#else
    return ".tar.gz";
#endif
}

auto UpgradeScratchParent() -> Fs::path
{
    if (const auto k_Root = TryGitCacheRoot())
    {
        return k_Root->parent_path() / "upgrade-tmp";
    }
    std::error_code ec;
    auto const k_SysTmp = Fs::temp_directory_path(ec);
    if (!ec && !k_SysTmp.empty())
    {
        return k_SysTmp / "agni-upgrade-tmp";
    }
    auto const k_Cwd = Fs::current_path(ec);
    return (ec ? Fs::path(".") : k_Cwd) / ".agni-upgrade-tmp";
}

struct TempDirGuard
{
    Fs::path m_Dir;
    explicit TempDirGuard(Fs::path path) : m_Dir(std::move(path))
    {
    }
    static auto Create(const Fs::path& parent, std::string_view tag) -> std::expected<TempDirGuard, Error>
    {
        std::error_code ec;
        Fs::create_directories(parent, ec);
        for (int attempt = 0; attempt < 32; ++attempt)
        {
            Fs::path cand = parent / (std::string(tag) + "-" + std::to_string(NextNonce()));
            if (Fs::create_directory(cand, ec) && !ec)
            {
                return TempDirGuard(std::move(cand));
            }
        }
        return MakeError("PKG0002", "cannot allocate temporary directory under " + parent.string());
    }
    TempDirGuard(TempDirGuard&& other) noexcept : m_Dir(std::exchange(other.m_Dir, {}))
    {
    }
    auto operator=(TempDirGuard&& other) noexcept -> TempDirGuard&
    {
        if (this != &other)
        {
            if (!m_Dir.empty())
            {
                std::error_code ec;
                Fs::remove_all(m_Dir, ec);
            }
            m_Dir = std::exchange(other.m_Dir, {});
        }
        return *this;
    }
    ~TempDirGuard()
    {
        if (!m_Dir.empty())
        {
            std::error_code ec;
            Fs::remove_all(m_Dir, ec);
        }
    }
    TempDirGuard(const TempDirGuard&) = delete;
    auto operator=(const TempDirGuard&) -> TempDirGuard& = delete;
};

auto FindProgram(const char* agniEnvSuffix, const char* exeName, const char* winSys32Name, const char* missingMsg)
    -> std::expected<std::string, Error>
{
    if (const auto k_Chosen = AbsAgniEnvPath(agniEnvSuffix))
    {
        return k_Chosen->string();
    }
#ifdef _WIN32
    constexpr char k_Sep = ';';
#else
    constexpr char k_Sep = ':';
#endif
    const auto k_PathEnv = TryEnvironmentValue("PATH").value_or(std::nullopt).value_or(std::string{});
    for (size_t start = 0; start <= k_PathEnv.size();)
    {
        auto end = k_PathEnv.find(k_Sep, start);
        if (end == std::string::npos)
        {
            end = k_PathEnv.size();
        }
        const auto k_Dir = k_PathEnv.substr(start, end - start);
        start = end + 1;
        if (k_Dir.empty())
        {
            continue;
        }
        std::error_code ec;
        const auto k_Cand = Fs::path(k_Dir) / exeName;
        if (k_Cand.is_absolute() && Fs::is_regular_file(k_Cand, ec))
        {
            return k_Cand.string();
        }
    }
#ifdef _WIN32
    if (winSys32Name != nullptr)
    {
        if (const auto k_Sys = AbsEnvPath("SystemRoot"))
        {
            std::error_code ec;
            const auto k_SysExe = *k_Sys / "System32" / winSys32Name;
            if (Fs::is_regular_file(k_SysExe, ec))
            {
                return k_SysExe.string();
            }
        }
    }
#else
    (void)winSys32Name;
#endif
    return MakeError("PKG0002", missingMsg);
}

auto FindCurlProgram() -> std::expected<std::string, Error>
{
    if (const auto k_Legacy = AbsEnvPath("CRUX_CURL"); !AbsAgniEnvPath("CURL") && k_Legacy)
    {
        return k_Legacy->string();
    }
#ifdef _WIN32
    return FindProgram("CURL", "curl.exe", "curl.exe", "upgrade requires `curl` on PATH (or an absolute AGNI_CURL)");
#else
    return FindProgram("CURL", "curl", nullptr, "upgrade requires `curl` on PATH (or an absolute AGNI_CURL)");
#endif
}

auto FindTarProgram() -> std::expected<std::string, Error>
{
#ifdef _WIN32
    return FindProgram("TAR", "tar.exe", "tar.exe", "upgrade requires `tar` on PATH (or an absolute AGNI_TAR)");
#else
    return FindProgram("TAR", "tar", nullptr, "upgrade requires `tar` on PATH (or an absolute AGNI_TAR)");
#endif
}

auto EscapeCurlCfg(std::string_view value) -> std::expected<std::string, Error>
{
    std::string out;
    out.reserve(value.size() + 4);
    out.push_back('"');
    for (char const k_C : value)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B < 0x20 || k_B == 0x7f)
        {
            return MakeError("PKG0001", "upgrade URL/header contains illegal control characters");
        }
        if (k_C == '\\' || k_C == '"')
        {
            out.push_back('\\');
        }
        out.push_back(k_C);
    }
    out.push_back('"');
    return out;
}

struct DownloadResponse
{
    int m_Status = 0;
    Fs::path m_FilePath;
    std::map<std::string, std::string> m_Headers;
};

auto CurrentEpochSeconds() -> int64_t
{
    const auto k_Now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::seconds>(k_Now).count();
}

auto IsRetryableHttpStatus(int status) -> bool
{
    return status == 429 || status == 502 || status == 503 || status == 504;
}

auto ComputeUpgradeBackoffMs(int retryIndex) -> int64_t
{
    const int64_t k_Jitter = static_cast<int64_t>(NextNonce() % 101U);
    const unsigned k_Shift = static_cast<unsigned>(std::clamp(retryIndex - 1, 0, 4));
    return static_cast<int64_t>(static_cast<uint64_t>(k_BaseUpgradeBackoffMs) << k_Shift) + k_Jitter;
}

auto IsGithubApiUrl(std::string_view url) -> bool
{
    if (!url.starts_with("https://"))
    {
        return false;
    }
    const std::string_view k_Rest = url.substr(8);
    const auto k_Slash = k_Rest.find('/');
    const std::string_view k_Host = k_Slash == std::string_view::npos ? k_Rest : k_Rest.substr(0, k_Slash);
    return AsciiLower(k_Host) == "api.github.com";
}

auto UpgradeHeaderValueCI(const std::map<std::string, std::string>& headers, std::string_view lowerName)
    -> std::optional<std::string_view>
{
    if (const auto k_It = headers.find(std::string(lowerName)); k_It != headers.end())
    {
        return k_It->second;
    }
    for (const auto& [k_K, k_V] : headers)
    {
        if (AsciiLower(k_K) == lowerName)
        {
            return k_V;
        }
    }
    return std::nullopt;
}

auto ParseHeaderDumpFile(const Fs::path& hdrPath) -> std::map<std::string, std::string>
{
    std::map<std::string, std::string> out;
    std::ifstream hf(hdrPath, std::ios::binary);
    std::string line;
    while (std::getline(hf, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (line.starts_with("HTTP/"))
        {
            out.clear();
            continue;
        }
        const auto k_Colon = line.find(':');
        if (k_Colon != std::string::npos)
        {
            std::string key = AsciiLower(TrimCopy(std::string_view(line).substr(0, k_Colon)));
            std::string val = TrimCopy(std::string_view(line).substr(k_Colon + 1));
            if (key == "cache-control")
            {
                const auto k_It = out.find(key);
                if (k_It != out.end() && !k_It->second.empty())
                {
                    k_It->second += ", ";
                    k_It->second += val;
                    continue;
                }
            }
            out[std::move(key)] = std::move(val);
        }
    }
    return out;
}

auto HttpGetToFileCurl(const std::string& url, const Fs::path& outPath, const Fs::path& hdrPath,
                       const std::vector<std::pair<std::string, std::string>>& headers, size_t maxBytes,
                       bool allowLoopbackHttp) -> std::expected<DownloadResponse, Error>
{
    const auto k_CurlExe = FindCurlProgram();
    if (!k_CurlExe)
    {
        return std::unexpected(k_CurlExe.error());
    }

    const auto k_EscUrl = EscapeCurlCfg(url);
    const auto k_EscHdr = EscapeCurlCfg(hdrPath.string());
    const auto k_EscOut = EscapeCurlCfg(outPath.string());
    if (!k_EscUrl)
    {
        return std::unexpected(k_EscUrl.error());
    }
    if (!k_EscHdr)
    {
        return std::unexpected(k_EscHdr.error());
    }
    if (!k_EscOut)
    {
        return std::unexpected(k_EscOut.error());
    }

    std::string cfg;
    cfg += "url = " + *k_EscUrl + "\n";
    cfg += "request = \"GET\"\n";
    cfg += "silent\nshow-error\nlocation\ncompressed\n";
    cfg += "connect-timeout = 15\n";
    cfg += "max-time = 300\n";
    cfg += "max-redirs = 10\n";
    if (allowLoopbackHttp)
    {
        cfg += "proto = \"=http,https\"\n";
        cfg += "proto-redir = \"=http,https\"\n";
    }
    else
    {
        cfg += "proto = \"=https\"\n";
        cfg += "proto-redir = \"=https\"\n";
    }
    cfg += "max-filesize = " + std::to_string(maxBytes) + "\n";
    cfg += "dump-header = " + *k_EscHdr + "\n";
    cfg += "output = " + *k_EscOut + "\n";
    cfg += "write-out = \"%{http_code}\"\n";
    for (const auto& [k_K, k_V] : headers)
    {
        std::string hdrLine = k_K;
        hdrLine += ": ";
        hdrLine += k_V;
        const auto k_EscLine = EscapeCurlCfg(hdrLine);
        if (!k_EscLine)
        {
            return std::unexpected(k_EscLine.error());
        }
        cfg += "header = ";
        cfg += *k_EscLine;
        cfg += '\n';
    }

    static const std::vector<std::string> k_StripEnv = {"AGNI_REGISTRY_TOKEN"};
    const auto k_Res = TryCaptureProcess({*k_CurlExe, "--config", "-"}, size_t{64} * 1024, false,
                                         k_UpgradeHttpTimeoutMs, &cfg, &k_StripEnv);
    if (!k_Res)
    {
        return MakeError("PKG0002", "HTTP request failed for " + Shown(url) + ": " + Shown(k_Res.error()));
    }
    if (k_Res->m_ExitCode != 0)
    {
        return MakeError("PKG0002", "HTTP request failed for " + Shown(url) + ": " + Shown(k_Res->m_Err));
    }

    DownloadResponse resp;
    resp.m_FilePath = outPath;
    const std::string k_CodeStr = TrimCopy(k_Res->m_Out);
    if (!k_CodeStr.empty())
    {
        int parsed = 0;
        const auto k_Fc = std::from_chars(k_CodeStr.data(), k_CodeStr.data() + k_CodeStr.size(), parsed);
        resp.m_Status = (k_Fc.ec == std::errc() && k_Fc.ptr == k_CodeStr.data() + k_CodeStr.size()) ? parsed : 0;
    }
    resp.m_Headers = ParseHeaderDumpFile(hdrPath);
    std::error_code ec;
    if (Fs::is_regular_file(outPath, ec))
    {
        const auto k_Sz = Fs::file_size(outPath, ec);
        if (ec || k_Sz > maxBytes)
        {
            return MakeError("PKG0007", "downloaded response exceeds size limit for " + Shown(url));
        }
    }
    return resp;
}

auto HttpGetToFile(const std::string& url, const Fs::path& outPath, const Fs::path& hdrPath,
                   const std::vector<std::pair<std::string, std::string>>& headers, size_t maxBytes,
                   bool allowLoopbackHttp) -> std::expected<DownloadResponse, Error>
{
    if (!ValidUpgradeUrl(url, allowLoopbackHttp))
    {
        return MakeError("PKG0001", "invalid or insecure upgrade URL: " + Shown(url));
    }
    const bool k_UseSubprocess =
        RegistryInternal::HasExplicitCurlOverride() || !RegistryInternal::NativeHttpAvailable();

    for (int attempt = 0; attempt < k_MaxUpgradeHttpAttempts; ++attempt)
    {
        std::expected<DownloadResponse, Error> res;
        bool transient = false;
        if (!k_UseSubprocess)
        {
            RegistryInternal::NativeHttpRequest nreq;
            nreq.m_Method = "GET";
            nreq.m_Url = url;
            nreq.m_Headers = headers;
            nreq.m_MaxDownloadBytes = maxBytes;
            nreq.m_ConnectTimeoutMs = 15 * 1000;
            nreq.m_TotalTimeoutMs = k_UpgradeHttpTimeoutMs;
            nreq.m_MaxRedirects = 10;
            nreq.m_AllowHttpLoopback = allowLoopbackHttp;
            nreq.m_FollowRedirects = true;
            nreq.m_OutputPath = outPath;
            auto nres = RegistryInternal::NativeHttpPerform(nreq, &transient);
            if (!nres)
            {
                res = std::unexpected(nres.error());
            }
            else
            {
                DownloadResponse mapped;
                mapped.m_Status = nres->m_Status;
                mapped.m_FilePath = outPath;
                mapped.m_Headers = std::move(nres->m_Headers);
                res = std::move(mapped);
            }
        }
        else
        {
            res = HttpGetToFileCurl(url, outPath, hdrPath, headers, maxBytes, allowLoopbackHttp);
        }

        if (!res)
        {
            if (transient && res.error().m_Code == "PKG0002" && attempt + 1 < k_MaxUpgradeHttpAttempts)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(ComputeUpgradeBackoffMs(attempt + 1)));
                continue;
            }
            return res;
        }
        if (IsRetryableHttpStatus(res->m_Status) && attempt + 1 < k_MaxUpgradeHttpAttempts)
        {
            int64_t waitMs = ComputeUpgradeBackoffMs(attempt + 1);
            if (const auto k_RetryAfter = RegistryInternal::ParseRetryAfterSeconds(res->m_Headers))
            {
                if (*k_RetryAfter > k_MaxUpgradeRetryAfterSecs)
                {
                    return res;
                }
                waitMs = *k_RetryAfter * 1000;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
            continue;
        }
        return res;
    }
    return MakeError("PKG0002", "HTTP request exhausted retries for " + Shown(url));
}

auto UpgradeCacheDir() -> Fs::path
{
    return UpgradeScratchParent().parent_path() / "upgrade";
}

struct UpgradeMetaCache
{
    bool m_HasMeta = false;
    int64_t m_FetchedAt = 0;
    int64_t m_MaxAge = 0;
    std::string m_Etag;
};

auto IsValidHeaderEtag(std::string_view etag) -> bool
{
    return !etag.empty() && std::all_of(etag.begin(), etag.end(),
                                        [](char c)
                                        {
                                            const auto k_B = static_cast<unsigned char>(c);
                                            return k_B >= 0x20 && k_B <= 0x7e;
                                        });
}

auto ReadUpgradeMeta(const Fs::path& metaPath) -> UpgradeMetaCache
{
    UpgradeMetaCache meta;
    std::error_code ec;
    if (!Fs::is_regular_file(metaPath, ec))
    {
        return meta;
    }
    const std::ifstream k_F(metaPath, std::ios::binary);
    if (!k_F)
    {
        return meta;
    }
    std::ostringstream ss;
    ss << k_F.rdbuf();
    auto parsed = Agni::Protocol::TryParseJson(ss.str());
    if (!parsed.m_Value || !parsed.m_Value->IsObject())
    {
        return meta;
    }
    const auto& j = *parsed.m_Value;
    if (const auto k_Fa = j.IntegerAt("fetched_at"); k_Fa && *k_Fa >= 0)
    {
        meta.m_FetchedAt = *k_Fa;
        meta.m_HasMeta = true;
    }
    if (const auto k_Ma = j.IntegerAt("max_age"))
    {
        meta.m_MaxAge = std::clamp<int64_t>(*k_Ma, 0, k_MaxUpgradeMetaMaxAgeSecs);
    }
    if (const auto* et = j.StringAt("etag"); et && IsValidHeaderEtag(*et))
    {
        meta.m_Etag = *et;
    }
    return meta;
}

void WriteUpgradeMeta(const Fs::path& metaPath, int64_t fetchedAt, int64_t maxAge, const std::string& etag)
{
    auto obj = Agni::Protocol::Json::Object();
    obj.Set("fetched_at", Agni::Protocol::Json::Number(std::max<int64_t>(0, fetchedAt)));
    obj.Set("max_age", Agni::Protocol::Json::Number(std::clamp<int64_t>(maxAge, 0, k_MaxUpgradeMetaMaxAgeSecs)));
    obj.Set("etag", Agni::Protocol::Json::String(IsValidHeaderEtag(etag) ? etag : std::string{}));
    if (!RegistryInternal::AtomicWriteText(metaPath, obj.Dump(), false))
    {
    }
}

auto ReadFileBounded(const Fs::path& path, size_t maxBytes) -> std::expected<std::string, Error>;

auto FetchReleaseJsonCached(const std::string& url, const Fs::path& jsonPath, const Fs::path& hdrPath,
                            const std::vector<std::pair<std::string, std::string>>& baseHeaders, size_t maxBytes,
                            bool allowLoopbackHttp) -> std::expected<DownloadResponse, Error>
{
    const Fs::path k_CacheDir = UpgradeCacheDir();
    const std::string k_Key = Agni::Sha256Hex(url).substr(0, 24);
    const Fs::path k_CachedJson = k_CacheDir / (k_Key + ".json");
    const Fs::path k_CachedMeta = k_CacheDir / (k_Key + ".meta");

    std::optional<std::string> cachedBody;
    std::error_code ec;
    if (Fs::is_regular_file(k_CachedJson, ec))
    {
        if (auto body = ReadFileBounded(k_CachedJson, maxBytes); body && !body->empty())
        {
            auto parsed = Agni::Protocol::TryParseJson(*body);
            if (parsed.m_Value && parsed.m_Value->IsObject())
            {
                cachedBody = std::move(*body);
            }
        }
    }
    const UpgradeMetaCache k_Meta = ReadUpgradeMeta(k_CachedMeta);
    const int64_t k_Now = CurrentEpochSeconds();
    const bool k_CacheFresh = cachedBody && k_Meta.m_HasMeta && k_Meta.m_FetchedAt >= 0 && k_Meta.m_MaxAge > 0 &&
                              k_Now >= k_Meta.m_FetchedAt && (k_Now - k_Meta.m_FetchedAt) < k_Meta.m_MaxAge;
    if (k_CacheFresh)
    {
        if (auto wrote = RegistryInternal::AtomicWriteText(jsonPath, *cachedBody, false); !wrote)
        {
            return std::unexpected(wrote.error());
        }
        DownloadResponse resp;
        resp.m_Status = 200;
        resp.m_FilePath = jsonPath;
        return resp;
    }

    std::vector<std::pair<std::string, std::string>> reqHeaders = baseHeaders;
    if (cachedBody && IsValidHeaderEtag(k_Meta.m_Etag))
    {
        reqHeaders.emplace_back("If-None-Match", k_Meta.m_Etag);
    }
    auto resp = HttpGetToFile(url, jsonPath, hdrPath, reqHeaders, maxBytes, allowLoopbackHttp);
    if (!resp)
    {
        return resp;
    }
    if (resp->m_Status == 304 && cachedBody)
    {
        const int64_t k_NewMaxAge =
            std::clamp<int64_t>(RegistryInternal::ParseCacheControlMaxAge(resp->m_Headers).value_or(k_Meta.m_MaxAge), 0,
                                k_MaxUpgradeMetaMaxAgeSecs);
        std::string newEtag = k_Meta.m_Etag;
        if (const auto k_Et = UpgradeHeaderValueCI(resp->m_Headers, "etag"); k_Et && IsValidHeaderEtag(*k_Et))
        {
            newEtag = std::string(*k_Et);
        }
        WriteUpgradeMeta(k_CachedMeta, k_Now, k_NewMaxAge, newEtag);
        if (auto wrote = RegistryInternal::AtomicWriteText(jsonPath, *cachedBody, false); !wrote)
        {
            return std::unexpected(wrote.error());
        }
        resp->m_Status = 200;
        return resp;
    }
    if (resp->m_Status == 200)
    {
        if (auto freshBody = ReadFileBounded(jsonPath, maxBytes); freshBody && !freshBody->empty())
        {
            auto parsed = Agni::Protocol::TryParseJson(*freshBody);
            if (parsed.m_Value && parsed.m_Value->IsObject())
            {
                const int64_t k_NewMaxAge =
                    std::clamp<int64_t>(RegistryInternal::ParseCacheControlMaxAge(resp->m_Headers).value_or(0), 0,
                                        k_MaxUpgradeMetaMaxAgeSecs);
                std::string newEtag;
                if (const auto k_Et = UpgradeHeaderValueCI(resp->m_Headers, "etag"); k_Et && IsValidHeaderEtag(*k_Et))
                {
                    newEtag = std::string(*k_Et);
                }
                if (k_NewMaxAge > 0 || !newEtag.empty())
                {
                    if (RegistryInternal::AtomicWriteText(k_CachedJson, *freshBody, false))
                    {
                        WriteUpgradeMeta(k_CachedMeta, k_Now, k_NewMaxAge, newEtag);
                    }
                }
            }
        }
    }
    return resp;
}

auto ReadFileBounded(const Fs::path& path, size_t maxBytes) -> std::expected<std::string, Error>
{
    std::error_code ec;
    const auto k_Sz = Fs::file_size(path, ec);
    if (ec || k_Sz > maxBytes)
    {
        return MakeError("PKG0007", "file exceeds size limit or cannot be read: " + path.string());
    }
    std::string out(static_cast<size_t>(k_Sz), '\0');
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return MakeError("PKG0002", "cannot open file: " + path.string());
    }
    if (k_Sz > 0)
    {
        in.read(out.data(), static_cast<std::streamsize>(k_Sz));
        if (!in)
        {
            return MakeError("PKG0002", "cannot read file: " + path.string());
        }
    }
    return out;
}

auto BodyErrorHint(const Fs::path& bodyPath) -> std::string
{
    std::error_code ec;
    if (!Fs::is_regular_file(bodyPath, ec))
    {
        return {};
    }
    const auto k_Sz = Fs::file_size(bodyPath, ec);
    if (ec || k_Sz == 0)
    {
        return {};
    }
    const size_t k_N = static_cast<size_t>(std::min<uintmax_t>(k_Sz, 4096));
    std::string text(k_N, '\0');
    std::ifstream in(bodyPath, std::ios::binary);
    if (!in)
    {
        return {};
    }
    in.read(text.data(), static_cast<std::streamsize>(k_N));
    text.resize(static_cast<size_t>(in.gcount()));
    auto parsed = Agni::Protocol::TryParseJson(text);
    if (!parsed.m_Value)
    {
        return Shown(text);
    }
    const auto& j = *parsed.m_Value;
    if (j.IsObject())
    {
        if (const auto* m = j.StringAt("message"); m && !m->empty())
        {
            return Shown(*m);
        }
        if (const auto* e = j.StringAt("error"); e && !e->empty())
        {
            return Shown(*e);
        }
    }
    return Shown(text);
}

auto FindSha256InSums(std::string_view sumsText, std::string_view targetFilename) -> std::optional<std::string>
{
    size_t pos = 0;
    while (pos <= sumsText.size())
    {
        size_t end = sumsText.find('\n', pos);
        if (end == std::string_view::npos)
        {
            end = sumsText.size();
        }
        const std::string k_Line = TrimCopy(sumsText.substr(pos, end - pos));
        pos = end + 1;
        if (k_Line.empty() || k_Line.front() == '#')
        {
            continue;
        }
        if (k_Line.size() < 66)
        {
            continue;
        }
        const std::string_view k_Digest = std::string_view(k_Line).substr(0, 64);
        if (!IsHex64(k_Digest))
        {
            continue;
        }
        size_t p = 64;
        if (k_Line[p] != ' ' && k_Line[p] != '\t')
        {
            continue;
        }
        while (p < k_Line.size() && (k_Line[p] == ' ' || k_Line[p] == '\t'))
        {
            ++p;
        }
        if (p < k_Line.size() && k_Line[p] == '*')
        {
            ++p;
        }
        std::string_view fname = std::string_view(k_Line).substr(p);
        if (fname.starts_with("./"))
        {
            fname.remove_prefix(2);
        }
        if (fname == targetFilename)
        {
            return AsciiLower(k_Digest);
        }
    }
    return std::nullopt;
}

auto ValidateArchiveEntryPath(std::string_view raw) -> std::expected<void, Error>
{
    std::string_view s = raw;
    if (!s.empty() && s.back() == '\r')
    {
        s.remove_suffix(1);
    }
    if (s.empty())
    {
        return {};
    }
    while (s.ends_with('/'))
    {
        s.remove_suffix(1);
    }
    if (s.empty() || s == ".")
    {
        return {};
    }
    if (s.starts_with("./"))
    {
        s.remove_prefix(2);
    }
    if (s.empty())
    {
        return {};
    }
    if (s.front() == '/' || s.front() == '\\')
    {
        return MakeError("PKG0007", "archive entry path escapes root: " + Shown(raw));
    }
    if (s.find('\\') != std::string_view::npos || s.find(':') != std::string_view::npos)
    {
        return MakeError("PKG0007", "archive entry path contains forbidden characters: " + Shown(raw));
    }
    for (size_t start = 0; start <= s.size();)
    {
        size_t end = s.find('/', start);
        if (end == std::string_view::npos)
        {
            end = s.size();
        }
        const std::string_view k_Seg = s.substr(start, end - start);
        if (k_Seg == "..")
        {
            return MakeError("PKG0007", "archive entry path contains '..': " + Shown(raw));
        }
        if (end == s.size())
        {
            break;
        }
        start = end + 1;
    }
    return {};
}

auto ExtractArchiveChecked(const Fs::path& archivePath, const Fs::path& extractDir) -> std::expected<void, Error>
{
    const auto k_TarExe = FindTarProgram();
    if (!k_TarExe)
    {
        return std::unexpected(k_TarExe.error());
    }
#ifdef _WIN32
    const char* listFlag = "-tf";
    const char* verboseFlag = "-tvf";
    const char* extractFlag = "-xf";
#else
    const char* listFlag = "-tzf";
    const char* verboseFlag = "-tvzf";
    const char* extractFlag = "-xzf";
#endif

    // 1. Validate all entry paths before extraction.
    const auto k_ListRes = TryCaptureProcess({*k_TarExe, listFlag, archivePath.string()}, size_t{8} * 1024 * 1024,
                                             false, k_UpgradeHttpTimeoutMs);
    if (!k_ListRes)
    {
        return MakeError("PKG0007", "cannot inspect release archive: " + Shown(k_ListRes.error()));
    }
    if (k_ListRes->m_ExitCode != 0)
    {
        return MakeError("PKG0007", "cannot inspect release archive: " + Shown(k_ListRes->m_Err));
    }
    size_t entryCount = 0;
    {
        std::istringstream iss(k_ListRes->m_Out);
        std::string line;
        while (std::getline(iss, line))
        {
            if (++entryCount > k_MaxArchiveEntries)
            {
                return MakeError("PKG0007", "release archive exceeds maximum entry count");
            }
            if (const auto k_Ok = ValidateArchiveEntryPath(line); !k_Ok)
            {
                return k_Ok;
            }
        }
    }

    // 2. Reject symlinks / hardlinks / special files before extracting.
    const auto k_VlistRes = TryCaptureProcess({*k_TarExe, verboseFlag, archivePath.string()}, size_t{16} * 1024 * 1024,
                                              false, k_UpgradeHttpTimeoutMs);
    if (!k_VlistRes)
    {
        return MakeError("PKG0007", "cannot inspect release archive metadata: " + Shown(k_VlistRes.error()));
    }
    if (k_VlistRes->m_ExitCode != 0)
    {
        return MakeError("PKG0007", "cannot inspect release archive metadata: " + Shown(k_VlistRes->m_Err));
    }
    {
        std::istringstream iss(k_VlistRes->m_Out);
        std::string line;
        while (std::getline(iss, line))
        {
            if (line.empty() || line == "\r")
            {
                continue;
            }
            if (line.front() != '-' && line.front() != 'd')
            {
                return MakeError("PKG0007", "release archive contains unsupported non-file entry");
            }
        }
    }

    // 3. Extract into isolated temporary directory.
    std::error_code ec;
    Fs::create_directories(extractDir, ec);
    if (ec)
    {
        return MakeError("PKG0002", "cannot create extraction directory " + extractDir.string());
    }
    const auto k_ExtRes = TryCaptureProcess({*k_TarExe, extractFlag, archivePath.string(), "-C", extractDir.string()},
                                            size_t{1024} * 1024, false, k_UpgradeHttpTimeoutMs);
    if (!k_ExtRes)
    {
        return MakeError("PKG0007", "failed to extract release archive: " + Shown(k_ExtRes.error()));
    }
    if (k_ExtRes->m_ExitCode != 0)
    {
        return MakeError("PKG0007", "failed to extract release archive: " + Shown(k_ExtRes->m_Err));
    }

    // 4. Verify no symlinks landed in extract_dir.
    for (Fs::recursive_directory_iterator it(extractDir, Fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec))
    {
        const auto k_St = Fs::symlink_status(it->path(), ec);
        if (ec || k_St.type() == Fs::file_type::symlink)
        {
            return MakeError("PKG0007", "extracted archive contains forbidden symbolic link");
        }
    }
    if (ec)
    {
        return MakeError("PKG0007", "failed to scan extracted archive tree");
    }
    return {};
}

auto LocatePayloadRoot(const Fs::path& extractDir) -> std::expected<Fs::path, Error>
{
    std::error_code ec;
    if (Fs::is_directory(extractDir / "bin", ec))
    {
        return extractDir;
    }
    std::vector<Fs::path> dirs;
    size_t files = 0;
    for (Fs::directory_iterator it(extractDir, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code entryEc;
        if (it->is_directory(entryEc))
        {
            dirs.push_back(it->path());
        }
        else
        {
            ++files;
        }
    }
    if (files == 0 && dirs.size() == 1 && Fs::is_directory(dirs[0] / "bin", ec))
    {
        return dirs[0];
    }
    return MakeError("PKG0007", "release archive does not contain expected bin/ directory");
}

auto CopyFileWithPerms(const Fs::path& src, const Fs::path& dst) -> std::expected<void, Error>
{
    std::error_code ec;
    Fs::copy_file(src, dst, Fs::copy_options::none, ec);
    if (ec)
    {
        return MakeError("PKG0003", "cannot stage file " + dst.string() + ": " + ec.message());
    }
#ifndef _WIN32
    const auto k_St = Fs::status(src, ec);
    if (!ec)
    {
        Fs::permissions(dst, k_St.permissions(), Fs::perm_options::replace, ec);
    }
#endif
    return {};
}

auto CopyDirRecursive(const Fs::path& srcDir, const Fs::path& dstDir) -> std::expected<void, Error>
{
    std::error_code ec;
    Fs::create_directories(dstDir, ec);
    if (ec)
    {
        return MakeError("PKG0003", "cannot create directory " + dstDir.string() + ": " + ec.message());
    }
    for (Fs::recursive_directory_iterator it(srcDir, ec), end; !ec && it != end; it.increment(ec))
    {
        const auto k_Rel = it->path().lexically_relative(srcDir);
        const Fs::path k_Target = dstDir / k_Rel;
        const auto k_St = Fs::symlink_status(it->path(), ec);
        if (ec || k_St.type() == Fs::file_type::symlink)
        {
            return MakeError("PKG0007", "refusing symbolic link in upgrade payload: " + k_Rel.string());
        }
        if (k_St.type() == Fs::file_type::directory)
        {
            Fs::create_directories(k_Target, ec);
            if (ec)
            {
                return MakeError("PKG0003", "cannot create directory " + k_Target.string());
            }
        }
        else if (k_St.type() == Fs::file_type::regular)
        {
            Fs::create_directories(k_Target.parent_path(), ec);
            if (ec)
            {
                return MakeError("PKG0003", "cannot create parent directory for " + k_Target.string());
            }
            if (const auto k_Ok = CopyFileWithPerms(it->path(), k_Target); !k_Ok)
            {
                return k_Ok;
            }
        }
        else
        {
            return MakeError("PKG0007", "unexpected upgrade entry: " + k_Rel.string());
        }
    }
    if (ec)
    {
        return MakeError("PKG0003", "cannot iterate directory " + srcDir.string() + ": " + ec.message());
    }
    return {};
}

// Validate the extracted package before touching the installation. The release producer
// checks exact source and archive bytes. The updater also needs a complete runnable layout.
auto RequireAsset(const Fs::path& path) -> std::expected<void, Error>
{
    std::error_code ec;
    if (!Fs::is_regular_file(Fs::symlink_status(path, ec)) || Fs::file_size(path, ec) == 0 || ec)
    {
        return MakeError("PKG0007", "missing or empty release file: " + path.string());
    }
    return {};
}

auto CheckPayload(const Fs::path& payload, const Fs::path& tool) -> std::expected<void, Error>
{
    const auto k_Bin = payload / "bin";
    if (const auto k_Ok = RequireAsset(k_Bin / tool); !k_Ok)
    {
        return k_Ok;
    }
    std::error_code ec;
    for (Fs::directory_iterator it(k_Bin, ec), end; it != end; it.increment(ec))
    {
        if (ec)
        {
            return MakeError("PKG0007", "cannot inspect release bin directory: " + ec.message());
        }
        if (it->path().filename() != tool)
        {
            return MakeError("PKG0007", "unexpected release bin entry: " + it->path().filename().string());
        }
    }
    if (ec)
    {
        return MakeError("PKG0007", "cannot inspect release bin directory: " + ec.message());
    }
    if (Fs::exists(payload / "stdlib", ec))
    {
        return MakeError("PKG0007", "expected the standard library under share/agni/stdlib");
    }
    for (const char* name :
         {"share/agni/stdlib/std/math.agni", "share/agni/debug/agni.natvis", "share/agni/debug/agni_lldb.py",
          "share/agni/debug/agni_gdb.py", "share/licenses/agni/tomlplusplus/LICENSE",
          "share/licenses/agni/tomlplusplus/NOTICE.md", "share/licenses/agni/LICENSE-LLVM.txt",
          "share/licenses/agni/LICENSE-compiler-rt.txt", "share/licenses/agni/LICENSE-llvm-libc.txt",
          "share/licenses/agni/LICENSE-CORE-MATH.txt", "share/licenses/agni/LICENSE-BLAKE3.txt"})
    {
        if (const auto k_Ok = RequireAsset(payload / name); !k_Ok)
        {
            return k_Ok;
        }
    }
    // Same required set as scripts/stage_vendors.py. Read DEPS and ARCHIVES with the
    // actual linker rules, always from this payload, even with a development stage set.
    const auto k_Vendor = payload / "lib/agni/vendor";
    const auto k_Inputs = Agni::VendorLinkInputs(
        {"argon2", "aws-lc", "blake3", "c-ares", "llhttp", "lz4", "nghttp2", "ngtcp2", "sqlite", "zlib-ng", "zstd"},
        k_Vendor);
    if (!k_Inputs.m_Error.empty())
    {
        return MakeError("PKG0007", "incomplete release vendor data: " + k_Inputs.m_Error);
    }
    for (const auto& name : k_Inputs.m_Libs)
    {
        if (const auto k_Ok = RequireAsset(k_Vendor / name / "NOTICE.txt"); !k_Ok)
        {
            return k_Ok;
        }
    }
    for (const auto& archive : k_Inputs.m_Archives)
    {
        if (const auto k_Ok = RequireAsset(archive); !k_Ok)
        {
            return k_Ok;
        }
    }
    return {};
}

// Check each parent before inspecting its children. The installation may share a prefix
// with unrelated programs, including a user-owned bin directory.
auto InstalledEntry(const Fs::path& prefix, const Fs::path& relative, Fs::file_type expected)
    -> std::expected<bool, Error>
{
    auto path = prefix;
    for (const auto& part : relative)
    {
        path /= part;
        std::error_code ec;
        const auto k_Type = Fs::symlink_status(path, ec).type();
        if (k_Type == Fs::file_type::not_found && (!ec || ec == std::errc::no_such_file_or_directory))
        {
            return false;
        }
        const auto k_Wanted = path == prefix / relative ? expected : Fs::file_type::directory;
        if (ec || k_Type != k_Wanted)
        {
            return MakeError("PKG0003", "unexpected install path: " + path.string());
        }
#ifdef _WIN32
        const auto k_Attributes = GetFileAttributesW(path.c_str());
        if (k_Attributes == INVALID_FILE_ATTRIBUTES || (k_Attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            return MakeError("PKG0003", "refusing linked or inaccessible install path: " + path.string());
        }
#endif
    }
    return true;
}

auto MoveUpgradeFile(const Fs::path& from, const Fs::path& to) -> std::error_code
{
    std::error_code ec;
    Fs::rename(from, to, ec);
#ifdef _WIN32
    for (int n = 0; ec == std::errc::permission_denied && n < 15; ++n)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Fs::rename(from, to, ec);
    }
#endif
    return ec;
}

struct UpgradeUnit
{
    Fs::path m_Current, m_Staged, m_Saved;
    bool m_Existing;
    bool m_Moved = false;
    bool m_Placed = false;
};

auto InstallPayload(const Fs::path& payload, const Fs::path& prefix, const Fs::path& self) -> std::expected<void, Error>
{
#ifdef _WIN32
    constexpr auto k_Suffix = ".exe";
#else
    constexpr auto k_Suffix = "";
#endif
    const Fs::path k_Tool = std::string(Agni::k_ToolName) + k_Suffix;
    const auto k_Executable = Fs::path("bin") / k_Tool;
    if (const auto k_Ok = CheckPayload(payload, k_Tool); !k_Ok)
    {
        return k_Ok;
    }
    std::error_code ec;
    const auto k_ExeInstalled = InstalledEntry(prefix, k_Executable, Fs::file_type::regular);
    if (!k_ExeInstalled)
    {
        return std::unexpected(k_ExeInstalled.error());
    }
    const bool k_SameExe = Fs::equivalent(self, prefix / k_Executable, ec) && !ec;
    if (!prefix.is_absolute() || prefix == prefix.root_path() || !*k_ExeInstalled || !k_SameExe)
    {
        return MakeError("PKG0003", "upgrade requires an installed bin/" + k_Tool.string());
    }
    const auto k_Previous = Fs::path("bin") / (std::string("agnic") + k_Suffix);
    const auto k_HasCurrentMath = InstalledEntry(prefix, "share/agni/stdlib/std/math.agni", Fs::file_type::regular);
    if (!k_HasCurrentMath)
    {
        return std::unexpected(k_HasCurrentMath.error());
    }
    const bool k_Current = *k_HasCurrentMath;
    bool legacy = false;
    if (!k_Current)
    {
        const auto k_HasPrev = InstalledEntry(prefix, k_Previous, Fs::file_type::regular);
        if (!k_HasPrev)
        {
            return std::unexpected(k_HasPrev.error());
        }
        const auto k_HasLegacyMath = InstalledEntry(prefix, "stdlib/std/math.agni", Fs::file_type::regular);
        if (!k_HasLegacyMath)
        {
            return std::unexpected(k_HasLegacyMath.error());
        }
        legacy = *k_HasPrev && *k_HasLegacyMath;
    }
    if (!k_Current && !legacy)
    {
        return MakeError("PKG0003", "cannot identify an Agni installation under " + prefix.string());
    }

    const auto k_Recovery = prefix / (".agni-recovery." + std::to_string(NextNonce()));
    std::vector<UpgradeUnit> units;
    if (legacy)
    {
        // Move former tools outside PATH. Do not remove equivalently named user programs.
        for (const char* name : {"agnic", "fmt-cx"})
        {
            const auto k_Rel = Fs::path("bin") / (std::string(name) + k_Suffix);
            const auto k_Path = prefix / k_Rel;
            if (!Fs::is_regular_file(Fs::symlink_status(k_Path, ec)))
            {
                continue;
            }
            const auto k_HasRel = InstalledEntry(prefix, k_Rel, Fs::file_type::regular);
            if (!k_HasRel)
            {
                return std::unexpected(k_HasRel.error());
            }
            if (!*k_HasRel)
            {
                continue;
            }
            units.push_back({k_Path, {}, k_Recovery / "old" / k_Rel, true});
        }
    }
    for (const char* item : {"share/agni/stdlib", "share/agni/debug", "share/licenses/agni", "lib/agni/vendor"})
    {
        const auto k_HasItem = InstalledEntry(prefix, item, Fs::file_type::directory);
        if (!k_HasItem)
        {
            return std::unexpected(k_HasItem.error());
        }
        units.push_back({prefix / item, k_Recovery / "new" / item, k_Recovery / "old" / item, *k_HasItem});
    }
    units.push_back(
        {prefix / k_Executable, k_Recovery / "new" / k_Executable, k_Recovery / "old" / k_Executable, true});

    // Stage on the destination volume. No old files move until all copies are complete.
    if (!Fs::create_directory(k_Recovery, ec) || ec)
    {
        return MakeError("PKG0003", "cannot reserve upgrade recovery directory " + k_Recovery.string());
    }
    auto const k_Rollback = [&](Error original) -> std::unexpected<Error>
    {
        bool restored = true;
        for (auto const& unit : std::views::reverse(units))
        {
            if (unit.m_Placed && MoveUpgradeFile(unit.m_Current, unit.m_Staged))
            {
                restored = false;
                continue;
            }
            if (unit.m_Moved && MoveUpgradeFile(unit.m_Saved, unit.m_Current))
            {
                restored = false;
            }
        }
        if (!restored)
        {
            return MakeError("PKG0003", "incomplete rollback, recover files from " + k_Recovery.string());
        }
        std::error_code rmEc;
        Fs::remove_all(k_Recovery, rmEc);
        return std::unexpected(std::move(original));
    };

    for (auto& unit : units)
    {
        if (unit.m_Existing)
        {
            Fs::create_directories(unit.m_Saved.parent_path(), ec);
            if (ec)
            {
                return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
        }
        if (unit.m_Staged.empty())
        {
            continue;
        }
        Fs::create_directories(unit.m_Current.parent_path(), ec);
        if (ec)
        {
            return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
        }
        Fs::create_directories(unit.m_Staged.parent_path(), ec);
        if (ec)
        {
            return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
        }
        if (&unit == &units.back())
        {
            if (const auto k_Ok = CopyFileWithPerms(payload / k_Executable, unit.m_Staged); !k_Ok)
            {
                return k_Rollback(k_Ok.error());
            }
#ifndef _WIN32
            // Preserve the existing access scope and never add special mode bits.
            const auto k_St = Fs::status(self, ec);
            if (ec)
            {
                return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
            const auto k_Access = k_St.permissions() & Fs::perms::all;
            Fs::permissions(unit.m_Staged, k_Access, Fs::perm_options::replace, ec);
            if (ec)
            {
                return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
            if (const auto k_Ok = CopyFileWithPerms(self, unit.m_Saved); !k_Ok)
            {
                return k_Rollback(k_Ok.error());
            }
            Fs::permissions(unit.m_Saved, k_Access, Fs::perm_options::replace, ec);
            if (ec)
            {
                return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
#endif
        }
        else
        {
            if (const auto k_Ok = CopyDirRecursive(payload / unit.m_Current.lexically_relative(prefix), unit.m_Staged);
                !k_Ok)
            {
                return k_Rollback(k_Ok.error());
            }
        }
    }
    for (auto& unit : units)
    {
#ifdef _WIN32
        const bool k_SaveFirst = unit.m_Existing;
#else
        // The old image was copied above. POSIX can rename over the running file atomically.
        const bool k_SaveFirst = unit.m_Existing && &unit != &units.back();
#endif
        if (k_SaveFirst)
        {
            if (auto const k_MoveEc = MoveUpgradeFile(unit.m_Current, unit.m_Saved))
            {
                return k_Rollback(
                    Error("PKG0003", "cannot save " + unit.m_Current.string() + ": " + k_MoveEc.message()));
            }
            unit.m_Moved = true;
        }
        if (!unit.m_Staged.empty())
        {
            if (auto const k_MoveEc = MoveUpgradeFile(unit.m_Staged, unit.m_Current))
            {
                return k_Rollback(
                    Error("PKG0003", "cannot install " + unit.m_Current.string() + ": " + k_MoveEc.message()));
            }
            unit.m_Placed = true;
        }
    }
    // Retain the prior release, including a running Windows executable, outside PATH.
    Fs::remove_all(k_Recovery / "new", ec);
    return {};
}

} // namespace

auto RunUpgrade(const UpgradeOptions& options) -> std::expected<UpgradeResult, Error>
{
    const std::string k_Repo = options.m_Repo.empty() ? std::string(k_DefaultUpgradeRepo) : options.m_Repo;
    if (!ValidRepoSlug(k_Repo))
    {
        return MakeError("PKG0001", "invalid --repo value '" + Shown(k_Repo) + "' (expected owner/repo)");
    }

    std::string rawApiUrl = options.m_ApiUrl;
    if (rawApiUrl.empty())
    {
        if (const auto k_EnvApi = Agni::TryAgniEnv("UPGRADE_API_URL"); k_EnvApi && *k_EnvApi && !(*k_EnvApi)->empty())
        {
            rawApiUrl = **k_EnvApi;
        }
        else
        {
            rawApiUrl = std::string(k_DefaultGithubApiUrl);
        }
    }
    const std::string k_ApiUrl = StripTrailingSlashes(rawApiUrl);
    const bool k_AllowLoopbackHttp = k_ApiUrl.starts_with("http://") && IsLoopbackHttp(k_ApiUrl.substr(7));
    if (!ValidUpgradeUrl(k_ApiUrl, k_AllowLoopbackHttp))
    {
        return MakeError("PKG0001", "invalid or insecure --api-url: " + Shown(k_ApiUrl));
    }

    const std::string k_CurrentVersion = NormalizeCurrentVersion(AGNI_COMPILER_VERSION);
    const auto k_CurrentSv = ParseSemver(k_CurrentVersion);
    if (!k_CurrentSv)
    {
        return MakeError("PKG0002", "cannot parse current compiler version: " + k_CurrentVersion);
    }

    std::string requestedVersion;
    if (!options.m_Version.empty())
    {
        requestedVersion = StripLeadingV(options.m_Version);
        if (!ParseSemver(requestedVersion))
        {
            return MakeError("PKG0001",
                             "invalid --version '" + Shown(options.m_Version) + "' (expected e.g. 0.5.0 or v0.5.0)");
        }
    }

    const auto k_SelfExeRes = Agni::TryExecutablePath();
    if (!k_SelfExeRes)
    {
        return MakeError("PKG0002", k_SelfExeRes.error());
    }
    const Fs::path& selfExe = *k_SelfExeRes;
    const Fs::path k_ExeDir = selfExe.parent_path();
    const bool k_HasBinDir = AsciiLower(k_ExeDir.filename().string()) == "bin";
    const Fs::path k_InstallRoot = k_HasBinDir ? k_ExeDir.parent_path() : k_ExeDir;

    auto scratchRes = TempDirGuard::Create(UpgradeScratchParent(), "upgrade");
    if (!scratchRes)
    {
        return std::unexpected(scratchRes.error());
    }
    TempDirGuard const k_Scratch = std::move(*scratchRes);
    const Fs::path k_HdrPath = k_Scratch.m_Dir / "headers.txt";
    const Fs::path k_JsonPath = k_Scratch.m_Dir / "release.json";

    std::vector<std::pair<std::string, std::string>> apiHeaders = {
        {"Accept", "application/vnd.github+json"},
        {"User-Agent", "agni/" + k_CurrentVersion},
    };
    if (IsGithubApiUrl(k_ApiUrl))
    {
        if (const auto k_Tok = TryEnvironmentValue("GITHUB_TOKEN"); k_Tok && *k_Tok && !(*k_Tok)->empty())
        {
            const std::string k_TrimTok = TrimCopy(**k_Tok);
            const bool k_CleanTok = !k_TrimTok.empty() && std::all_of(k_TrimTok.begin(), k_TrimTok.end(),
                                                                      [](char c)
                                                                      {
                                                                          const auto k_B =
                                                                              static_cast<unsigned char>(c);
                                                                          return k_B >= 0x21 && k_B < 0x7f;
                                                                      });
            if (k_CleanTok)
            {
                apiHeaders.emplace_back("Authorization", "Bearer " + k_TrimTok);
            }
        }
    }

    DownloadResponse relResp;
    if (requestedVersion.empty())
    {
        const std::string k_Url = k_ApiUrl + "/repos/" + k_Repo + "/releases/latest";
        if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
        {
            std::cerr << "[upgrade] querying " << k_Url << "\n";
        }
        auto resp = FetchReleaseJsonCached(k_Url, k_JsonPath, k_HdrPath, apiHeaders, k_MaxApiResponseBytes,
                                           k_AllowLoopbackHttp);
        if (!resp)
        {
            return std::unexpected(resp.error());
        }
        relResp = std::move(*resp);
        if (relResp.m_Status != 200)
        {
            return MakeError("PKG0002", "failed to fetch latest release for " + k_Repo + " (HTTP " +
                                            std::to_string(relResp.m_Status) + "): " + BodyErrorHint(k_JsonPath));
        }
    }
    else
    {
        const std::string k_UrlV = k_ApiUrl + "/repos/" + k_Repo + "/releases/tags/v" + requestedVersion;
        if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
        {
            std::cerr << "[upgrade] querying " << k_UrlV << "\n";
        }
        auto resp = FetchReleaseJsonCached(k_UrlV, k_JsonPath, k_HdrPath, apiHeaders, k_MaxApiResponseBytes,
                                           k_AllowLoopbackHttp);
        if (!resp)
        {
            return std::unexpected(resp.error());
        }
        relResp = std::move(*resp);
        if (relResp.m_Status == 404)
        {
            const std::string k_UrlBare = k_ApiUrl + "/repos/" + k_Repo + "/releases/tags/" + requestedVersion;
            if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
            {
                std::cerr << "[upgrade] querying " << k_UrlBare << "\n";
            }
            resp = FetchReleaseJsonCached(k_UrlBare, k_JsonPath, k_HdrPath, apiHeaders, k_MaxApiResponseBytes,
                                          k_AllowLoopbackHttp);
            if (!resp)
            {
                return std::unexpected(resp.error());
            }
            relResp = std::move(*resp);
        }
        if (relResp.m_Status != 200)
        {
            return MakeError("PKG0002", "release " + requestedVersion + " not found for " + k_Repo + " (HTTP " +
                                            std::to_string(relResp.m_Status) + "): " + BodyErrorHint(k_JsonPath));
        }
    }

    const auto k_ReleaseBody = ReadFileBounded(k_JsonPath, k_MaxApiResponseBytes);
    if (!k_ReleaseBody)
    {
        return std::unexpected(k_ReleaseBody.error());
    }
    auto relOutcome = Agni::Protocol::TryParseJson(*k_ReleaseBody);
    if (!relOutcome.m_Value)
    {
        return MakeError("PKG0007", "malformed JSON in release metadata from " + Shown(k_ApiUrl));
    }
    const auto& relJson = *relOutcome.m_Value;
    if (!relJson.IsObject())
    {
        return MakeError("PKG0007", "release metadata response is not a JSON object");
    }

    const auto* tagPtr = relJson.StringAt("tag_name");
    if (!tagPtr || tagPtr->empty())
    {
        return MakeError("PKG0007", "release metadata is missing tag_name");
    }
    const std::string k_TagName = *tagPtr;
    const std::string k_TargetVersion = StripLeadingV(k_TagName);
    const auto k_TargetSv = ParseSemver(k_TargetVersion);
    if (!k_TargetSv)
    {
        return MakeError("PKG0007", "release tag_name is not valid semver: " + Shown(k_TagName));
    }

    const std::string k_Slug(PlatformSlug());
    const std::string k_Ext(PlatformArchiveExt());
    std::string expectedAsset = "agni-" + k_TargetVersion + "-" + k_Slug + k_Ext;
    const std::string k_AltAsset = "agni-v" + k_TargetVersion + "-" + k_Slug + k_Ext;

    UpgradeResult result;
    result.m_CurrentVersion = k_CurrentVersion;
    result.m_TargetVersion = k_TargetVersion;
    result.m_TagName = k_TagName;
    result.m_Repo = k_Repo;
    result.m_AssetName = expectedAsset;
    result.m_InstallRoot = k_InstallRoot.string();
    result.m_CheckOnly = options.m_CheckOnly;
    result.m_UpdateAvailable = (*k_TargetSv > *k_CurrentSv);
    result.m_Forced = options.m_Force;

    if (options.m_CheckOnly)
    {
        return result;
    }

    const bool k_SameOrOlder = requestedVersion.empty() ? (*k_TargetSv <= *k_CurrentSv) : (*k_TargetSv == *k_CurrentSv);
    if (k_SameOrOlder && !options.m_Force)
    {
        return result;
    }

    const auto* assets = relJson.Get("assets");
    if (!assets || !assets->IsArray())
    {
        return MakeError("PKG0007", "release " + k_TagName + " contains no assets");
    }

    std::string assetUrl;
    std::string altAssetUrl;
    std::string sumsUrl;
    for (const auto& item : assets->Items())
    {
        if (!item.IsObject())
        {
            continue;
        }
        const auto* name = item.StringAt("name");
        const auto* dl = item.StringAt("browser_download_url");
        if (!name || !dl)
        {
            continue;
        }
        if (*name == expectedAsset)
        {
            assetUrl = *dl;
        }
        else if (*name == k_AltAsset)
        {
            altAssetUrl = *dl;
        }
        else if (*name == "SHA256SUMS.txt")
        {
            sumsUrl = *dl;
        }
    }
    if (assetUrl.empty() && !altAssetUrl.empty())
    {
        expectedAsset = k_AltAsset;
        assetUrl = altAssetUrl;
        result.m_AssetName = expectedAsset;
    }
    if (assetUrl.empty())
    {
        return MakeError("PKG0007", "release " + k_TagName + " does not contain asset '" + expectedAsset + "'");
    }
    if (sumsUrl.empty())
    {
        return MakeError("PKG0007", "release " + k_TagName + " does not contain SHA256SUMS.txt");
    }

    const std::vector<std::pair<std::string, std::string>> k_DlHeaders = {
        {"User-Agent", "agni/" + k_CurrentVersion},
    };

    const Fs::path k_SumsPath = k_Scratch.m_Dir / "SHA256SUMS.txt";
    if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
    {
        std::cerr << "[upgrade] downloading " << sumsUrl << "\n";
    }
    const auto k_SumsResp =
        HttpGetToFile(sumsUrl, k_SumsPath, k_HdrPath, k_DlHeaders, k_MaxChecksumFileBytes, k_AllowLoopbackHttp);
    if (!k_SumsResp)
    {
        return std::unexpected(k_SumsResp.error());
    }
    if (k_SumsResp->m_Status != 200)
    {
        return MakeError("PKG0002",
                         "failed to download SHA256SUMS.txt (HTTP " + std::to_string(k_SumsResp->m_Status) + ")");
    }
    const auto k_SumsText = ReadFileBounded(k_SumsPath, k_MaxChecksumFileBytes);
    if (!k_SumsText)
    {
        return std::unexpected(k_SumsText.error());
    }
    const auto k_WantSha256 = FindSha256InSums(*k_SumsText, expectedAsset);
    if (!k_WantSha256)
    {
        return MakeError("PKG0007", "SHA256SUMS.txt does not list checksum for '" + expectedAsset + "'");
    }

    const Fs::path k_ArchivePath = k_Scratch.m_Dir / expectedAsset;
    if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
    {
        std::cerr << "[upgrade] downloading " << assetUrl << "\n";
    }
    const auto k_ArcResp =
        HttpGetToFile(assetUrl, k_ArchivePath, k_HdrPath, k_DlHeaders, k_MaxArchiveDownloadBytes, k_AllowLoopbackHttp);
    if (!k_ArcResp)
    {
        return std::unexpected(k_ArcResp.error());
    }
    if (k_ArcResp->m_Status != 200)
    {
        return MakeError("PKG0002",
                         "failed to download " + expectedAsset + " (HTTP " + std::to_string(k_ArcResp->m_Status) + ")");
    }

    const auto k_ArchiveBytes = ReadFileBounded(k_ArchivePath, k_MaxArchiveDownloadBytes);
    if (!k_ArchiveBytes)
    {
        return std::unexpected(k_ArchiveBytes.error());
    }
    const std::string k_GotSha256 = Agni::Sha256Hex(*k_ArchiveBytes);
    if (k_GotSha256 != *k_WantSha256)
    {
        return MakeError("PKG0007", "SHA-256 checksum mismatch for '" + expectedAsset + "': expected " + *k_WantSha256 +
                                        ", got " + k_GotSha256);
    }

    const Fs::path k_ExtractDir = k_Scratch.m_Dir / "extracted";
    if (const auto k_Ok = ExtractArchiveChecked(k_ArchivePath, k_ExtractDir); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    const auto k_PayloadRoot = LocatePayloadRoot(k_ExtractDir);
    if (!k_PayloadRoot)
    {
        return std::unexpected(k_PayloadRoot.error());
    }

    if (!k_HasBinDir)
    {
        return MakeError("PKG0003", "upgrade requires the installed tool in a bin directory");
    }
    if (const auto k_Ok = InstallPayload(*k_PayloadRoot, k_InstallRoot, selfExe); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }

    result.m_Upgraded = true;
    return result;
}

} // namespace Agni::Project
