#include "package/registry/HttpClient.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <aclapi.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "config.hpp"
#include "DiagnosticRender.hpp"
#include "package/Error.hpp"
#include "package/registry/Common.hpp"
#include "package/registry/NativeHttp.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace Agni::Project::RegistryInternal
{
namespace Fs = std::filesystem;
namespace
{

constexpr unsigned k_HttpTimeoutMs = 120 * 1000;
constexpr int k_MaxIdempotentAttempts = 3;
constexpr int64_t k_MaxRetryAfterWaitSecs = 60;
constexpr int64_t k_BaseRetryBackoffMs = 200;
constexpr int64_t k_DefaultConfigMaxAgeSecs = 0;
constexpr int64_t k_MaxConfigMaxAgeSecs = int64_t{86400} * 30;

auto IsValidHeaderEtag(std::string_view etag) -> bool
{
    return !etag.empty() && std::all_of(etag.begin(), etag.end(),
                                        [](char c)
                                        {
                                            const auto k_B = static_cast<unsigned char>(c);
                                            return k_B >= 0x20 && k_B <= 0x7e;
                                        });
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

auto NormalizeCompilerVersion(std::string_view raw) -> std::string
{
    if (!raw.empty() && (raw.front() == 'v' || raw.front() == 'V'))
    {
        raw.remove_prefix(1);
    }
    constexpr std::string_view k_Suffix = "-prototype";
    if (raw.ends_with(k_Suffix))
    {
        raw.remove_suffix(k_Suffix.size());
    }
    return std::string(raw);
}

auto DefaultUserAgent() -> std::string
{
    return "agni/" + NormalizeCompilerVersion(AGNI_COMPILER_VERSION);
}

auto HasUserAgentHeader(const std::vector<std::pair<std::string, std::string>>& headers) -> bool
{
    return std::any_of(headers.begin(), headers.end(),
                       [](const auto& kv)
                       {
                           return AsciiLower(kv.first) == "user-agent";
                       });
}

auto FindHeaderCI(const std::map<std::string, std::string>& headers, std::string_view lowerName)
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

auto CurrentEpochSeconds() -> int64_t
{
    const auto k_Now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::seconds>(k_Now).count();
}

// Howard Hinnant's civil-to-days algorithm (UTC, zero locale/timezone dependence).
auto DaysFromCivil(int64_t y, unsigned m, unsigned d) -> int64_t
{
    y -= m <= 2 ? 1 : 0;
    const int64_t k_Era = (y >= 0 ? y : y - 399) / 400;
    const auto k_Yoe = static_cast<unsigned>(y - (k_Era * 400));
    const unsigned k_Mp = m > 2 ? (m - 3U) : (m + 9U);
    const unsigned k_Doy = (((153U * k_Mp) + 2U) / 5U) + d - 1U;
    const unsigned k_Doe = (k_Yoe * 365U) + (k_Yoe / 4U) - (k_Yoe / 100U) + k_Doy;
    return (k_Era * 146097) + static_cast<int64_t>(k_Doe) - 719468;
}

auto ParseMonthAbbr(std::string_view mon) -> std::optional<unsigned>
{
    static constexpr std::array<std::string_view, 12> k_Months = {"jan", "feb", "mar", "apr", "may", "jun",
                                                                  "jul", "aug", "sep", "oct", "nov", "dec"};
    const std::string k_Lower = AsciiLower(mon);
    for (size_t i = 0; i < k_Months.size(); ++i)
    {
        if (k_Lower == k_Months[i])
        {
            return static_cast<unsigned>(i + 1);
        }
    }
    return std::nullopt;
}

auto ParseIntStrict(std::string_view s) -> std::optional<int64_t>
{
    if (s.empty())
    {
        return std::nullopt;
    }
    int64_t val = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (k_Ec != std::errc{} || k_Ptr != s.data() + s.size())
    {
        return std::nullopt;
    }
    return val;
}

// Parses RFC 9110 IMF-fixdate (e.g. "Wed, 21 Oct 2015 07:28:00 GMT") to Unix epoch seconds.
auto ParseHttpDateToEpoch(std::string_view raw) -> std::optional<int64_t>
{
    const auto k_Comma = raw.find(',');
    if (k_Comma == std::string_view::npos)
    {
        return std::nullopt;
    }
    const std::string_view k_Rest = raw.substr(k_Comma + 1);
    std::vector<std::string_view> tok;
    size_t pos = 0;
    while (pos < k_Rest.size())
    {
        while (pos < k_Rest.size() && k_Rest[pos] == ' ')
        {
            ++pos;
        }
        size_t end = pos;
        while (end < k_Rest.size() && k_Rest[end] != ' ')
        {
            ++end;
        }
        if (end > pos)
        {
            tok.push_back(k_Rest.substr(pos, end - pos));
        }
        pos = end;
    }
    // Expected tokens: DD MMM YYYY HH:MM:SS GMT
    if (tok.size() != 5 || AsciiLower(tok[4]) != "gmt" || tok[3].size() != 8 || tok[3][2] != ':' || tok[3][5] != ':')
    {
        return std::nullopt;
    }
    const auto k_Day = ParseIntStrict(tok[0]);
    const auto k_Mon = ParseMonthAbbr(tok[1]);
    const auto k_Year = ParseIntStrict(tok[2]);
    const auto k_Hour = ParseIntStrict(tok[3].substr(0, 2));
    const auto k_Min = ParseIntStrict(tok[3].substr(3, 2));
    const auto k_Sec = ParseIntStrict(tok[3].substr(6, 2));
    if (!k_Day || !k_Mon || !k_Year || !k_Hour || !k_Min || !k_Sec)
    {
        return std::nullopt;
    }
    if (*k_Day < 1 || *k_Day > 31 || *k_Year < 1970 || *k_Year > 9999 || *k_Hour < 0 || *k_Hour > 23 || *k_Min < 0 ||
        *k_Min > 59 || *k_Sec < 0 || *k_Sec > 60)
    {
        return std::nullopt;
    }
    const int64_t k_Days = DaysFromCivil(*k_Year, *k_Mon, static_cast<unsigned>(*k_Day));
    return (k_Days * 86400) + (*k_Hour * 3600) + (*k_Min * 60) + *k_Sec;
}

auto IsRetryableStatus(int status) -> bool
{
    return status == 429 || status == 502 || status == 503 || status == 504;
}

auto ComputeBackoffMs(int retryIndex) -> int64_t
{
    std::random_device rd;
    const int64_t k_Jitter = static_cast<int64_t>(rd() % 101U);
    const unsigned k_Shift = static_cast<unsigned>(std::clamp(retryIndex - 1, 0, 4));
    return static_cast<int64_t>(static_cast<uint64_t>(k_BaseRetryBackoffMs) << k_Shift) + k_Jitter;
}

struct CachedConfigEndpoints
{
    std::string m_ApiUrl;
    std::string m_IndexUrl;
    std::string m_DlUrl;
};

struct CachedConfigEntry
{
    CachedConfigEndpoints m_Endpoints;
    int64_t m_ExpiresAt = 0;
};

struct ConfigCacheState
{
    std::mutex m_Mutex;
    std::map<std::pair<std::string, std::string>, CachedConfigEntry> m_Entries;
};

auto GlobalConfigCache() -> ConfigCacheState&
{
    static ConfigCacheState state;
    return state;
}

struct ConfigMeta
{
    bool m_HasMeta = false;
    int64_t m_FetchedAt = 0;
    int64_t m_MaxAge = k_DefaultConfigMaxAgeSecs;
    std::string m_Etag;
};

auto ReadConfigMeta(const Fs::path& metaPath) -> ConfigMeta
{
    ConfigMeta meta;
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
        meta.m_MaxAge = std::clamp<int64_t>(*k_Ma, 0, k_MaxConfigMaxAgeSecs);
    }
    if (const auto* et = j.StringAt("etag"); et && IsValidHeaderEtag(*et))
    {
        meta.m_Etag = *et;
    }
    return meta;
}

void WriteConfigMeta(const Fs::path& metaPath, int64_t fetchedAt, int64_t maxAge, const std::string& etag)
{
    auto obj = Agni::Protocol::Json::Object();
    obj.Set("fetched_at", Agni::Protocol::Json::Number(std::max<int64_t>(0, fetchedAt)));
    obj.Set("max_age", Agni::Protocol::Json::Number(std::clamp<int64_t>(maxAge, 0, k_MaxConfigMaxAgeSecs)));
    obj.Set("etag", Agni::Protocol::Json::String(IsValidHeaderEtag(etag) ? etag : std::string{}));
    if (!AtomicWriteText(metaPath, obj.Dump(), false))
    {
    }
}

auto ParseConfigEndpoints(const std::string& raw) -> std::expected<std::optional<CachedConfigEndpoints>, Error>
{
    auto parsed = Agni::Protocol::TryParseJson(raw);
    if (!parsed.m_Value || !parsed.m_Value->IsObject())
    {
        return std::optional<CachedConfigEndpoints>{std::nullopt};
    }
    const auto& j = *parsed.m_Value;
    CachedConfigEndpoints out;
    if (const auto* api = j.StringAt("api"); api && !api->empty())
    {
        if (!ValidRegistryUrl(*api))
        {
            return RegError("PKG0001", "registry config.json contains invalid api URL");
        }
        out.m_ApiUrl = CanonicalRegistryUrl(*api);
    }
    if (const auto* idx = j.StringAt("index"); idx && !idx->empty())
    {
        if (!ValidRegistryUrl(*idx))
        {
            return RegError("PKG0001", "registry config.json contains invalid index URL");
        }
        out.m_IndexUrl = CanonicalRegistryUrl(*idx);
    }
    if (const auto* dl = j.StringAt("dl"); dl && !dl->empty())
    {
        if (!ValidRegistryUrl(*dl))
        {
            return RegError("PKG0001", "registry config.json contains invalid dl URL");
        }
        out.m_DlUrl = CanonicalRegistryUrl(*dl);
    }
    return std::optional<CachedConfigEndpoints>{std::move(out)};
}

void ApplyConfigEndpoints(RegistryConfig& cfg, const CachedConfigEndpoints& ep, bool fillApi, bool fillIndex,
                          bool fillDl)
{
    if (fillApi && !ep.m_ApiUrl.empty())
    {
        cfg.m_ApiUrl = ep.m_ApiUrl;
    }
    if (fillIndex && !ep.m_IndexUrl.empty())
    {
        cfg.m_IndexUrl = ep.m_IndexUrl;
    }
    if (fillDl && !ep.m_DlUrl.empty())
    {
        cfg.m_DlUrl = ep.m_DlUrl;
    }
}

} // namespace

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

auto RegistryDirId(std::string_view canonicalUrl) -> std::string
{
    return Agni::Sha256Hex(canonicalUrl).substr(0, 24);
}

auto JsonTextView(const std::vector<uint8_t>& bytes) -> std::string
{
    return std::string(bytes.begin(), bytes.end());
}

auto AllowInsecureRegistry() -> bool
{
    if (const auto k_V = TryAgniEnv("ALLOW_INSECURE_REGISTRY"); k_V && *k_V)
    {
        return **k_V == "1" || AsciiLower(**k_V) == "true";
    }
    return false;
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

auto TempDirGuard::Create(const Fs::path& parent, std::string_view tag) -> std::expected<TempDirGuard, Error>
{
    std::error_code ec;
    Fs::create_directories(parent, ec);
    std::random_device rd;
    for (int attempt = 0; attempt < 32; ++attempt)
    {
        const auto k_Nonce = (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
        Fs::path cand = parent / (std::string(tag) + "-" + std::to_string(k_Nonce));
        if (Fs::create_directory(cand, ec) && !ec)
        {
            TempDirGuard guard;
            guard.m_Dir = std::move(cand);
            return guard;
        }
    }
    return RegError("PKG0002", "cannot allocate temporary directory under " + parent.string());
}

TempDirGuard::~TempDirGuard()
{
    if (!m_Dir.empty())
    {
        std::error_code ec;
        Fs::remove_all(m_Dir, ec);
        if (ec)
        {
            std::fputs("warning: failed to remove temporary registry directory\n", stderr);
        }
    }
}

auto TempDirGuard::operator=(TempDirGuard&& other) noexcept -> TempDirGuard&
{
    if (this != &other)
    {
        if (!m_Dir.empty())
        {
            std::error_code ec;
            Fs::remove_all(m_Dir, ec);
            if (ec)
            {
                std::fputs("warning: failed to remove temporary registry directory\n", stderr);
            }
        }
        m_Dir = std::move(other.m_Dir);
        other.m_Dir.clear();
    }
    return *this;
}

auto AtomicWriteText(const Fs::path& target, std::string_view content, bool ownerOnly) -> std::expected<void, Error>
{
    std::error_code ec;
    Fs::create_directories(target.parent_path(), ec);
    if (ec)
    {
        return RegError("PKG0003", "cannot create directory for " + target.string());
    }
    std::random_device rd;
    const auto k_Nonce = (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
    Fs::path tmp = target;
    tmp += ".tmp-" + std::to_string(k_Nonce);
    {
#ifndef _WIN32
        const mode_t k_Mode = ownerOnly ? 0600U : 0644U;
        const int k_OpenFlags = static_cast<int>(static_cast<unsigned>(O_WRONLY) | static_cast<unsigned>(O_CREAT) |
                                                 static_cast<unsigned>(O_EXCL));
        const int k_Fd = ::open(tmp.c_str(), k_OpenFlags, k_Mode);
        if (k_Fd < 0)
        {
            return RegError("PKG0003", "cannot stage file " + tmp.string());
        }
        size_t written = 0;
        while (written < content.size())
        {
            const ssize_t k_N = ::write(k_Fd, content.data() + written, content.size() - written);
            if (k_N <= 0)
            {
                ::close(k_Fd);
                Fs::remove(tmp, ec);
                return RegError("PKG0003", "cannot write file " + tmp.string());
            }
            written += static_cast<size_t>(k_N);
        }
        if (ownerOnly && ::fchmod(k_Fd, 0600) != 0)
        {
            ::close(k_Fd);
            Fs::remove(tmp, ec);
            return RegError("PKG0003", "cannot restrict permissions on " + tmp.string());
        }
        if (::close(k_Fd) != 0)
        {
            Fs::remove(tmp, ec);
            return RegError("PKG0003", "cannot finalize file " + tmp.string());
        }
#else
        if (ownerOnly)
        {
            HANDLE tokenHandle = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tokenHandle))
            {
                return RegError("PKG0003", "cannot query process token for credentials ACL");
            }
            DWORD needed = 0;
            GetTokenInformation(tokenHandle, TokenUser, nullptr, 0, &needed);
            std::vector<uint8_t> tokBuf(needed);
            if (needed < sizeof(TOKEN_USER) ||
                !GetTokenInformation(tokenHandle, TokenUser, tokBuf.data(), needed, &needed))
            {
                CloseHandle(tokenHandle);
                return RegError("PKG0003", "cannot query user SID for credentials ACL");
            }
            TOKEN_USER user{};
            std::memcpy(&user, tokBuf.data(), sizeof(TOKEN_USER));
            EXPLICIT_ACCESSW ea{};
            ea.grfAccessPermissions = FILE_ALL_ACCESS;
            ea.grfAccessMode = SET_ACCESS;
            ea.grfInheritance = NO_INHERITANCE;
            ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
            ea.Trustee.ptstrName = static_cast<LPWSTR>(user.User.Sid);
            PACL newDacl = nullptr;
            if (SetEntriesInAclW(1, &ea, nullptr, &newDacl) != ERROR_SUCCESS || !newDacl)
            {
                CloseHandle(tokenHandle);
                return RegError("PKG0003", "cannot build owner-only DACL for credentials file");
            }
            SECURITY_DESCRIPTOR sd{};
            if (!InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) ||
                !SetSecurityDescriptorDacl(&sd, TRUE, newDacl, FALSE) ||
                !SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
            {
                LocalFree(newDacl);
                CloseHandle(tokenHandle);
                return RegError("PKG0003", "cannot initialize owner-only security descriptor");
            }
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.lpSecurityDescriptor = &sd;
            sa.bInheritHandle = FALSE;
            HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            LocalFree(newDacl);
            CloseHandle(tokenHandle);
            if (h == INVALID_HANDLE_VALUE)
            {
                return RegError("PKG0003", "cannot create owner-only credentials file " + tmp.string());
            }
            size_t written = 0;
            while (written < content.size())
            {
                const DWORD k_Chunk = static_cast<DWORD>(std::min<size_t>(content.size() - written, size_t{64} * 1024));
                DWORD n = 0;
                if (!WriteFile(h, content.data() + written, k_Chunk, &n, nullptr) || n == 0)
                {
                    CloseHandle(h);
                    Fs::remove(tmp, ec);
                    return RegError("PKG0003", "cannot write credentials file " + tmp.string());
                }
                written += static_cast<size_t>(n);
            }
            const bool k_Flushed = FlushFileBuffers(h) != FALSE;
            const bool k_Closed = CloseHandle(h) != FALSE;
            if (!k_Flushed || !k_Closed)
            {
                Fs::remove(tmp, ec);
                return RegError("PKG0003", "cannot flush credentials file " + tmp.string());
            }
        }
        else
        {
            std::ofstream out(tmp, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                   static_cast<unsigned>(std::ios::trunc)));
            if (!out)
            {
                return RegError("PKG0003", "cannot stage file " + tmp.string());
            }
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
            out.flush();
            if (!out)
            {
                out.close();
                Fs::remove(tmp, ec);
                return RegError("PKG0003", "cannot write file " + tmp.string());
            }
            out.close();
        }
#endif
    }
    if (auto published = Agni::TryPublishFile(tmp, target); !published)
    {
        Fs::remove(tmp, ec);
        return RegError("PKG0003", published.error());
    }
    return {};
}

auto CheckCredentialsPermissions(const Fs::path& credPath) -> std::expected<void, Error>
{
#ifndef _WIN32
    struct stat st{};
    if (::lstat(credPath.c_str(), &st) == 0)
    {
        if (!S_ISREG(st.st_mode))
        {
            return RegError("PKG0003",
                            "credentials file " + credPath.string() + " must be a regular file (not a symlink)");
        }
        if (st.st_uid != ::getuid())
        {
            return RegError("PKG0003", "credentials file " + credPath.string() + " is not owned by the current user");
        }
        if ((st.st_mode & 0077U) != 0U)
        {
            return RegError("PKG0003", "credentials file " + credPath.string() +
                                           " is accessible by group/others; fix with `chmod 600`");
        }
    }
#else
    (void)credPath;
#endif
    return {};
}

auto FindCurlProgram() -> std::expected<std::string, Error>
{
    if (const auto k_Chosen = AbsAgniEnvPath("CURL"))
    {
        return k_Chosen->string();
    }
    if (const auto k_Legacy = AbsEnvPath("CRUX_CURL"))
    {
        return k_Legacy->string();
    }
#ifdef _WIN32
    constexpr char k_Sep = ';';
    constexpr const char* k_Name = "curl.exe";
#else
    constexpr char k_Sep = ':';
    constexpr const char* k_Name = "curl";
#endif
    const auto k_PathVal = TryEnvironmentValue("PATH");
    if (!k_PathVal)
    {
        return RegError("PKG0002", k_PathVal.error());
    }
    const auto k_PathEnv = k_PathVal->value_or(std::string{});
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
        const auto k_Cand = Fs::path(k_Dir) / k_Name;
        if (k_Cand.is_absolute() && Fs::is_regular_file(k_Cand, ec))
        {
            return k_Cand.string();
        }
    }
#ifdef _WIN32
    if (const auto k_Sys = AbsEnvPath("SystemRoot"))
    {
        std::error_code ec;
        const auto k_SysCurl = *k_Sys / "System32" / "curl.exe";
        if (Fs::is_regular_file(k_SysCurl, ec))
        {
            return k_SysCurl.string();
        }
    }
#endif
    return RegError("PKG0002", "registry operations require `curl` on PATH (or an absolute AGNI_CURL)");
}

auto EscapeCurlCfg(std::string_view value) -> std::expected<std::string, Error>
{
    std::string out;
    out.reserve(value.size() + 4);
    out.push_back('"');
    for (const char k_C : value)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B < 0x20 || k_B == 0x7f)
        {
            return RegError("PKG0001", "registry request value contains illegal control characters");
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

auto ParseCacheControlMaxAge(const std::map<std::string, std::string>& headers) -> std::optional<int64_t>
{
    const auto k_Raw = FindHeaderCI(headers, "cache-control");
    if (!k_Raw || k_Raw->empty())
    {
        return std::nullopt;
    }
    bool noCache = false;
    std::optional<int64_t> maxAge;
    size_t pos = 0;
    while (pos <= k_Raw->size())
    {
        size_t comma = k_Raw->find(',', pos);
        if (comma == std::string_view::npos)
        {
            comma = k_Raw->size();
        }
        const std::string k_Dir = AsciiLower(TrimCopy(k_Raw->substr(pos, comma - pos)));
        pos = comma + 1;
        if (k_Dir.empty())
        {
            continue;
        }
        if (k_Dir == "no-store" || k_Dir == "no-cache")
        {
            noCache = true;
            continue;
        }
        if (k_Dir.starts_with("max-age="))
        {
            std::string_view val = std::string_view(k_Dir).substr(8);
            if (val.size() >= 2 && val.front() == '"' && val.back() == '"')
            {
                val = val.substr(1, val.size() - 2);
            }
            if (const auto k_Parsed = ParseIntStrict(val))
            {
                maxAge = std::max<int64_t>(0, *k_Parsed);
            }
        }
    }
    if (noCache)
    {
        return int64_t{0};
    }
    return maxAge;
}

auto ParseRetryAfterSeconds(const std::map<std::string, std::string>& headers) -> std::optional<int64_t>
{
    const auto k_Raw = FindHeaderCI(headers, "retry-after");
    if (!k_Raw)
    {
        return std::nullopt;
    }
    const std::string k_Trimmed = TrimCopy(*k_Raw);
    if (k_Trimmed.empty())
    {
        return std::nullopt;
    }
    if (const auto k_Delta = ParseIntStrict(k_Trimmed); k_Delta && *k_Delta >= 0)
    {
        return *k_Delta;
    }
    if (const auto k_Epoch = ParseHttpDateToEpoch(k_Trimmed))
    {
        return std::max<int64_t>(0, *k_Epoch - CurrentEpochSeconds());
    }
    return std::nullopt;
}

void ClearConfigJsonMemoryCache()
{
    const std::lock_guard<std::mutex> k_Lock(GlobalConfigCache().m_Mutex);
    GlobalConfigCache().m_Entries.clear();
}

namespace
{

auto HttpRequestCurlSubprocess(const std::string& method, const std::string& url,
                               const std::vector<std::pair<std::string, std::string>>& headers,
                               const std::vector<uint8_t>* reqBody, size_t maxDownload)
    -> std::expected<HttpResponse, Error>
{
    const auto k_CurlExe = FindCurlProgram();
    if (!k_CurlExe)
    {
        return std::unexpected(k_CurlExe.error());
    }
    const auto k_CacheRoot = TryRegistryCacheRoot();
    if (!k_CacheRoot)
    {
        return std::unexpected(k_CacheRoot.error());
    }
    auto scratch = TempDirGuard::Create(*k_CacheRoot / "tmp", "http");
    if (!scratch)
    {
        return std::unexpected(scratch.error());
    }
    const Fs::path k_HdrPath = scratch->m_Dir / "headers.txt";
    const Fs::path k_OutPath = scratch->m_Dir / "body.bin";
    const Fs::path k_ReqPath = scratch->m_Dir / "req.bin";

    const auto k_EscUrl = EscapeCurlCfg(url);
    if (!k_EscUrl)
    {
        return std::unexpected(k_EscUrl.error());
    }
    const auto k_EscMethod = EscapeCurlCfg(method);
    if (!k_EscMethod)
    {
        return std::unexpected(k_EscMethod.error());
    }
    const auto k_EscHdr = EscapeCurlCfg(k_HdrPath.string());
    if (!k_EscHdr)
    {
        return std::unexpected(k_EscHdr.error());
    }
    const auto k_EscOut = EscapeCurlCfg(k_OutPath.string());
    if (!k_EscOut)
    {
        return std::unexpected(k_EscOut.error());
    }

    std::string cfg;
    cfg += "url = " + *k_EscUrl + "\n";
    cfg += "request = " + *k_EscMethod + "\n";
    cfg += "silent\nshow-error\nlocation\ncompressed\n";
    cfg += "connect-timeout = 15\n";
    cfg += "max-time = 120\n";
    cfg += "max-redirs = 3\n";
    if (url.starts_with("http://") && AllowInsecureRegistry())
    {
        cfg += "proto = \"=http,https\"\n";
        cfg += "proto-redir = \"=http,https\"\n";
    }
    else
    {
        cfg += "proto = \"=https\"\n";
        cfg += "proto-redir = \"=https\"\n";
    }
    cfg += "max-filesize = " + std::to_string(maxDownload) + "\n";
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
    if (reqBody != nullptr)
    {
        std::ofstream reqOut(k_ReqPath, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                        static_cast<unsigned>(std::ios::trunc)));
        if (!reqOut)
        {
            return RegError("PKG0002", "cannot stage HTTP request payload");
        }
        if (!reqBody->empty())
        {
            std::array<char, 65536> buf{};
            size_t written = 0;
            while (written < reqBody->size())
            {
                const size_t k_Chunk = std::min(buf.size(), reqBody->size() - written);
                std::memcpy(buf.data(), reqBody->data() + written, k_Chunk);
                reqOut.write(buf.data(), static_cast<std::streamsize>(k_Chunk));
                written += k_Chunk;
            }
        }
        reqOut.close();
        const auto k_EscReq = EscapeCurlCfg("@" + k_ReqPath.string());
        if (!k_EscReq)
        {
            return std::unexpected(k_EscReq.error());
        }
        cfg += "data-binary = " + *k_EscReq + "\n";
    }

    static const std::vector<std::string> k_StripEnv = {"AGNI_REGISTRY_TOKEN"};
    const auto k_Res =
        TryCaptureProcess({*k_CurlExe, "--config", "-"}, size_t{64} * 1024, false, k_HttpTimeoutMs, &cfg, &k_StripEnv);
    if (!k_Res)
    {
        return RegError("PKG0002", "HTTP request failed for " + Shown(url) + ": " + Shown(k_Res.error()));
    }
    if (k_Res->m_ExitCode != 0)
    {
        return RegError("PKG0002", "HTTP request failed for " + Shown(url) + ": " + Shown(k_Res->m_Err));
    }
    HttpResponse resp;
    const std::string k_CodeStr = TrimCopy(k_Res->m_Out);
    if (!k_CodeStr.empty())
    {
        int parsedStatus = 0;
        const auto [k_Ptr, k_Ec] = std::from_chars(k_CodeStr.data(), k_CodeStr.data() + k_CodeStr.size(), parsedStatus);
        resp.m_Status = (k_Ec == std::errc{} && k_Ptr == k_CodeStr.data() + k_CodeStr.size()) ? parsedStatus : 0;
    }
    {
        std::ifstream hf(k_HdrPath, std::ios::binary);
        std::string line;
        while (std::getline(hf, line))
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (line.starts_with("HTTP/"))
            {
                resp.m_Headers.clear();
                continue;
            }
            const auto k_Colon = line.find(':');
            if (k_Colon != std::string::npos)
            {
                std::string key = AsciiLower(TrimCopy(std::string_view(line).substr(0, k_Colon)));
                std::string val = TrimCopy(std::string_view(line).substr(k_Colon + 1));
                if (key == "cache-control")
                {
                    const auto k_It = resp.m_Headers.find(key);
                    if (k_It != resp.m_Headers.end() && !k_It->second.empty())
                    {
                        k_It->second += ", ";
                        k_It->second += val;
                        continue;
                    }
                }
                resp.m_Headers[std::move(key)] = std::move(val);
            }
        }
    }
    {
        std::error_code ec;
        if (Fs::is_regular_file(k_OutPath, ec))
        {
            const auto k_Sz = Fs::file_size(k_OutPath, ec);
            if (ec || k_Sz > maxDownload)
            {
                return RegError("PKG0007", "registry response exceeds size limit for " + Shown(url));
            }
            resp.m_Body.resize(static_cast<size_t>(k_Sz));
            std::ifstream bf(k_OutPath, std::ios::binary);
            if (k_Sz > 0)
            {
                std::array<char, 65536> buf{};
                size_t got = 0;
                const size_t k_Total = static_cast<size_t>(k_Sz);
                while (got < k_Total && bf)
                {
                    const size_t k_Chunk = std::min(buf.size(), k_Total - got);
                    bf.read(buf.data(), static_cast<std::streamsize>(k_Chunk));
                    const auto k_Read = static_cast<size_t>(bf.gcount());
                    if (k_Read == 0)
                    {
                        break;
                    }
                    std::memcpy(resp.m_Body.data() + got, buf.data(), k_Read);
                    got += k_Read;
                }
            }
        }
    }
    return resp;
}

} // namespace

auto HttpRequest(const std::string& method, const std::string& url,
                 const std::vector<std::pair<std::string, std::string>>& headers, const std::vector<uint8_t>* reqBody,
                 size_t maxDownload) -> std::expected<HttpResponse, Error>
{
    if (!ValidRegistryUrl(url))
    {
        return RegError("PKG0001", "invalid registry request URL: " + Shown(url));
    }
    std::vector<std::pair<std::string, std::string>> effectiveHeaders = headers;
    if (!HasUserAgentHeader(effectiveHeaders))
    {
        effectiveHeaders.emplace_back("User-Agent", DefaultUserAgent());
    }

    const bool k_UseSubprocess = HasExplicitCurlOverride() || !NativeHttpAvailable();
    const bool k_AllowHttpLoopback = url.starts_with("http://") && AllowInsecureRegistry();
    const bool k_IsIdempotent = (method == "GET" || method == "HEAD");
    const int k_MaxAttempts = k_IsIdempotent ? k_MaxIdempotentAttempts : 1;

    for (int attempt = 0; attempt < k_MaxAttempts; ++attempt)
    {
        std::expected<HttpResponse, Error> res;
        bool transient = false;
        if (!k_UseSubprocess)
        {
            NativeHttpRequest nreq;
            nreq.m_Method = method;
            nreq.m_Url = url;
            nreq.m_Headers = effectiveHeaders;
            nreq.m_Body = reqBody;
            nreq.m_MaxDownloadBytes = maxDownload;
            nreq.m_ConnectTimeoutMs = 15 * 1000;
            nreq.m_TotalTimeoutMs = k_HttpTimeoutMs;
            nreq.m_MaxRedirects = 3;
            nreq.m_AllowHttpLoopback = k_AllowHttpLoopback;
            nreq.m_FollowRedirects = true;
            auto nres = NativeHttpPerform(nreq, &transient);
            if (!nres)
            {
                res = std::unexpected(nres.error());
            }
            else
            {
                HttpResponse mapped;
                mapped.m_Status = nres->m_Status;
                mapped.m_Body = std::move(nres->m_Body);
                mapped.m_Headers = std::move(nres->m_Headers);
                res = std::move(mapped);
            }
        }
        else
        {
            res = HttpRequestCurlSubprocess(method, url, effectiveHeaders, reqBody, maxDownload);
        }

        if (!res)
        {
            if (k_IsIdempotent && transient && res.error().m_Code == "PKG0002" && attempt + 1 < k_MaxAttempts)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(ComputeBackoffMs(attempt + 1)));
                continue;
            }
            return res;
        }
        if (k_IsIdempotent && IsRetryableStatus(res->m_Status) && attempt + 1 < k_MaxAttempts)
        {
            int64_t waitMs = ComputeBackoffMs(attempt + 1);
            if (const auto k_RetryAfter = ParseRetryAfterSeconds(res->m_Headers))
            {
                if (*k_RetryAfter > k_MaxRetryAfterWaitSecs)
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
    return RegError("PKG0002", "HTTP request exhausted retries for " + Shown(url));
}

auto BodyErrorHint(const HttpResponse& resp) -> std::string
{
    if (resp.m_Body.empty())
    {
        return {};
    }
    const size_t k_PreviewLen = std::min(resp.m_Body.size(), size_t{4096});
    const std::string k_Text(resp.m_Body.begin(), resp.m_Body.begin() + static_cast<std::ptrdiff_t>(k_PreviewLen));
    auto parsed = Agni::Protocol::TryParseJson(k_Text);
    if (!parsed.m_Value)
    {
        return Shown(k_Text);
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
    return Shown(k_Text);
}

auto HydrateConfigJson(RegistryConfig& cfg, bool offline, bool allowRemote, bool fillApi, bool fillIndex, bool fillDl)
    -> std::expected<void, Error>
{
    if (!fillApi && !fillIndex && !fillDl)
    {
        return {};
    }

    const auto k_CacheRoot = TryRegistryCacheRoot();
    if (!k_CacheRoot)
    {
        return std::unexpected(k_CacheRoot.error());
    }
    const Fs::path k_CacheDir = *k_CacheRoot / RegistryDirId(cfg.m_CanonicalUrl);
    const Fs::path k_CachedCfgFile = k_CacheDir / "config.json";
    const Fs::path k_CachedMetaFile = k_CacheDir / "config.json.meta";
    const std::pair<std::string, std::string> k_MemKey{k_CacheDir.string(), cfg.m_CanonicalUrl};
    const int64_t k_Now = CurrentEpochSeconds();

    // 1. Check in-process memory cache keyed by (cacheDir, canonicalUrl) with TTL check.
    {
        const std::lock_guard<std::mutex> k_Lock(GlobalConfigCache().m_Mutex);
        if (const auto k_It = GlobalConfigCache().m_Entries.find(k_MemKey); k_It != GlobalConfigCache().m_Entries.end())
        {
            if (k_Now < k_It->second.m_ExpiresAt)
            {
                ApplyConfigEndpoints(cfg, k_It->second.m_Endpoints, fillApi, fillIndex, fillDl);
                return {};
            }
            GlobalConfigCache().m_Entries.erase(k_It);
        }
    }

    const auto k_MemoAndApply = [&](const CachedConfigEndpoints& ep, int64_t expiresAt)
    {
        if (expiresAt > k_Now)
        {
            const std::lock_guard<std::mutex> k_Lock(GlobalConfigCache().m_Mutex);
            GlobalConfigCache().m_Entries[k_MemKey] = CachedConfigEntry{ep, expiresAt};
        }
        ApplyConfigEndpoints(cfg, ep, fillApi, fillIndex, fillDl);
    };

    // 2. Load on-disk config.json + config.json.meta.
    std::optional<CachedConfigEndpoints> diskEp;
    std::error_code ec;
    if (Fs::is_regular_file(k_CachedCfgFile, ec))
    {
        const std::ifstream k_F(k_CachedCfgFile, std::ios::binary);
        std::ostringstream ss;
        ss << k_F.rdbuf();
        const auto k_Parsed = ParseConfigEndpoints(ss.str());
        if (!k_Parsed)
        {
            return std::unexpected(k_Parsed.error());
        }
        diskEp = *k_Parsed;
    }
    const ConfigMeta k_Meta = ReadConfigMeta(k_CachedMetaFile);
    const bool k_DiskFresh = k_Meta.m_HasMeta && k_Meta.m_FetchedAt >= 0 && k_Meta.m_MaxAge > 0 &&
                             k_Now >= k_Meta.m_FetchedAt && (k_Now - k_Meta.m_FetchedAt) < k_Meta.m_MaxAge;

    if (diskEp && k_DiskFresh)
    {
        k_MemoAndApply(*diskEp, k_Meta.m_FetchedAt + k_Meta.m_MaxAge);
        return {};
    }
    if (diskEp && (offline || !allowRemote))
    {
        // Do not memoize offline/non-remote reads without a fresh TTL.
        ApplyConfigEndpoints(cfg, *diskEp, fillApi, fillIndex, fillDl);
        return {};
    }
    if (offline || !allowRemote)
    {
        return {};
    }

    // 3. Revalidate or fetch config.json from remote registry.
    std::vector<std::pair<std::string, std::string>> reqHeaders;
    if (diskEp && IsValidHeaderEtag(k_Meta.m_Etag))
    {
        reqHeaders.emplace_back("If-None-Match", k_Meta.m_Etag);
    }
    const auto k_Resp =
        HttpRequest("GET", cfg.m_CanonicalUrl + "/config.json", reqHeaders, nullptr, size_t{256} * 1024);
    if (!k_Resp)
    {
        if (k_Resp.error().m_Code == "PKG0001")
        {
            return std::unexpected(k_Resp.error());
        }
        if (diskEp)
        {
            // Never memoize stale error fallbacks.
            ApplyConfigEndpoints(cfg, *diskEp, fillApi, fillIndex, fillDl);
        }
        return {};
    }
    if (k_Resp->m_Status == 304 && diskEp)
    {
        const int64_t k_NewMaxAge = std::clamp<int64_t>(
            ParseCacheControlMaxAge(k_Resp->m_Headers).value_or(k_Meta.m_MaxAge), 0, k_MaxConfigMaxAgeSecs);
        std::string newEtag = k_Meta.m_Etag;
        if (const auto k_Et = FindHeaderCI(k_Resp->m_Headers, "etag"); k_Et && IsValidHeaderEtag(*k_Et))
        {
            newEtag = std::string(*k_Et);
        }
        WriteConfigMeta(k_CachedMetaFile, k_Now, k_NewMaxAge, newEtag);
        k_MemoAndApply(*diskEp, k_NewMaxAge > 0 ? (k_Now + k_NewMaxAge) : 0);
        return {};
    }
    if (k_Resp->m_Status == 200 && !k_Resp->m_Body.empty())
    {
        const std::string k_JsonText = JsonTextView(k_Resp->m_Body);
        const auto k_Parsed = ParseConfigEndpoints(k_JsonText);
        if (!k_Parsed)
        {
            return std::unexpected(k_Parsed.error());
        }
        if (*k_Parsed)
        {
            if (auto wrote = AtomicWriteText(k_CachedCfgFile, k_JsonText, false); !wrote)
            {
                if (wrote.error().m_Code == "PKG0001")
                {
                    return std::unexpected(wrote.error());
                }
            }
            const int64_t k_NewMaxAge =
                std::clamp<int64_t>(ParseCacheControlMaxAge(k_Resp->m_Headers).value_or(k_DefaultConfigMaxAgeSecs), 0,
                                    k_MaxConfigMaxAgeSecs);
            std::string etag;
            if (const auto k_Et = FindHeaderCI(k_Resp->m_Headers, "etag"); k_Et && IsValidHeaderEtag(*k_Et))
            {
                etag = std::string(*k_Et);
            }
            WriteConfigMeta(k_CachedMetaFile, k_Now, k_NewMaxAge, etag);
            k_MemoAndApply(**k_Parsed, k_NewMaxAge > 0 ? (k_Now + k_NewMaxAge) : 0);
            return {};
        }
    }
    if (diskEp)
    {
        // Never memoize stale fallback on unexpected/5xx status.
        ApplyConfigEndpoints(cfg, *diskEp, fillApi, fillIndex, fillDl);
    }
    return {};
}

} // namespace Agni::Project::RegistryInternal
