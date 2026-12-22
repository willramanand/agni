#include "package/registry/NativeHttp.hpp"

#include "config.hpp"
#include "package/Error.hpp"
#include "package/registry/Common.hpp"
#include "platform/Environment.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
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

#include <winhttp.h>
#else
#include <dlfcn.h>
#endif

namespace Agni::Project::RegistryInternal
{
namespace Fs = std::filesystem;
namespace
{

constexpr size_t k_MaxUrlLength = 4096;
#ifdef _WIN32
constexpr size_t k_MaxPoolConnections = 32;
constexpr size_t k_ReadChunkBytes = 65536;
#endif

auto AsciiLower(std::string_view s) -> std::string
{
    std::string out(s);
    for (char& c : out)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

auto TrimSv(std::string_view sv) -> std::string_view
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
    return sv.substr(b, e - b);
}

auto NormalizeVersion(std::string_view raw) -> std::string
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
    return "agni/" + NormalizeVersion(AGNI_COMPILER_VERSION);
}

auto HasControlChars(std::string_view s) -> bool
{
    for (const char k_C : s)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B < 0x20 || k_B == 0x7f)
        {
            return true;
        }
    }
    return false;
}

auto ValidateHeaders(const std::vector<std::pair<std::string, std::string>>& headers) -> std::expected<void, Error>
{
    for (const auto& [k_Name, k_Val] : headers)
    {
        if (k_Name.empty() || HasControlChars(k_Name) || HasControlChars(k_Val))
        {
            return RegError("PKG0001", "HTTP header contains invalid or control characters");
        }
        if (k_Name.find(':') != std::string::npos || k_Name.find(' ') != std::string::npos)
        {
            return RegError("PKG0001", "HTTP header name contains forbidden characters");
        }
    }
    return {};
}

auto IsLoopbackHost(std::string_view lowerHost) -> bool
{
    return lowerHost == "127.0.0.1" || lowerHost == "localhost" || lowerHost == "::1" || lowerHost == "[::1]";
}

struct ParsedUrl
{
    std::string m_Scheme;        // "https" or "http"
    std::string m_Host;          // lowercased; IPv6 without brackets (for WinHttpConnect)
    std::string m_AuthorityHost; // lowercased; IPv6 with brackets (for Origin/pool key)
    uint16_t m_Port = 0;
    std::string m_PathAndQuery; // starts with '/'

    [[nodiscard]]
    auto PoolKey() const -> std::string
    {
        return m_Scheme + "://" + m_AuthorityHost + ":" + std::to_string(m_Port);
    }

    [[nodiscard]]
    auto OriginKey() const -> std::string
    {
        return PoolKey();
    }
};

auto ParseUrlStrict(std::string_view url, bool allowHttpLoopback) -> std::expected<ParsedUrl, Error>
{
    if (url.empty() || url.size() > k_MaxUrlLength)
    {
        return RegError("PKG0001", "invalid HTTP URL length: " + Shown(url));
    }
    for (const char k_C : url)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B <= 0x20 || k_B >= 0x7f || k_C == '\\')
        {
            return RegError("PKG0001", "HTTP URL contains forbidden characters: " + Shown(url));
        }
    }
    const auto k_SchemeEnd = url.find("://");
    if (k_SchemeEnd == std::string_view::npos)
    {
        return RegError("PKG0001", "HTTP URL missing scheme: " + Shown(url));
    }
    ParsedUrl out;
    out.m_Scheme = AsciiLower(url.substr(0, k_SchemeEnd));
    if (out.m_Scheme != "https" && out.m_Scheme != "http")
    {
        return RegError("PKG0001", "disallowed HTTP scheme: " + Shown(url));
    }

    std::string_view rest = url.substr(k_SchemeEnd + 3);
    // Strip fragment if present (RFC 9110 redirect target may include '#').
    if (const auto k_Hash = rest.find('#'); k_Hash != std::string_view::npos)
    {
        rest = rest.substr(0, k_Hash);
    }
    const auto k_PathPos = rest.find_first_of("/?");
    const std::string_view k_Authority = k_PathPos == std::string_view::npos ? rest : rest.substr(0, k_PathPos);
    if (k_Authority.empty() || k_Authority.find('@') != std::string_view::npos)
    {
        return RegError("PKG0001", "invalid HTTP URL authority: " + Shown(url));
    }
    if (k_PathPos == std::string_view::npos)
    {
        out.m_PathAndQuery = "/";
    }
    else if (rest[k_PathPos] == '?')
    {
        out.m_PathAndQuery = "/";
        out.m_PathAndQuery.append(rest.substr(k_PathPos));
    }
    else
    {
        out.m_PathAndQuery = std::string(rest.substr(k_PathPos));
    }

    std::string_view portStr;
    if (k_Authority.front() == '[')
    {
        const auto k_Close = k_Authority.find(']');
        if (k_Close == std::string_view::npos)
        {
            return RegError("PKG0001", "unclosed IPv6 literal in URL: " + Shown(url));
        }
        out.m_Host = AsciiLower(k_Authority.substr(1, k_Close - 1));
        if (out.m_Host.empty())
        {
            return RegError("PKG0001", "empty IPv6 literal in URL: " + Shown(url));
        }
        out.m_AuthorityHost = "[" + out.m_Host + "]";
        const std::string_view k_Tail = k_Authority.substr(k_Close + 1);
        if (!k_Tail.empty())
        {
            if (k_Tail.front() != ':' || k_Tail.size() == 1)
            {
                return RegError("PKG0001", "invalid port in URL: " + Shown(url));
            }
            portStr = k_Tail.substr(1);
        }
    }
    else
    {
        const auto k_Colon = k_Authority.rfind(':');
        const std::string_view k_RawHost =
            k_Colon == std::string_view::npos ? k_Authority : k_Authority.substr(0, k_Colon);
        if (k_RawHost.empty() || k_RawHost.front() == '.' || k_RawHost.find('[') != std::string_view::npos ||
            k_RawHost.find(']') != std::string_view::npos)
        {
            return RegError("PKG0001", "invalid host in URL: " + Shown(url));
        }
        out.m_Host = AsciiLower(k_RawHost);
        out.m_AuthorityHost = out.m_Host;
        if (k_Colon != std::string_view::npos)
        {
            portStr = k_Authority.substr(k_Colon + 1);
        }
    }

    if (portStr.empty())
    {
        out.m_Port = out.m_Scheme == "https" ? uint16_t{443} : uint16_t{80};
    }
    else
    {
        uint32_t parsedPort = 0;
        const auto [k_Ptr, k_Ec] = std::from_chars(portStr.data(), portStr.data() + portStr.size(), parsedPort);
        if (k_Ec != std::errc{} || k_Ptr != portStr.data() + portStr.size() || parsedPort == 0 || parsedPort > 65535)
        {
            return RegError("PKG0001", "invalid port number in URL: " + Shown(url));
        }
        out.m_Port = static_cast<uint16_t>(parsedPort);
    }

    if (out.m_Scheme == "http" && (!allowHttpLoopback || !IsLoopbackHost(out.m_Host)))
    {
        return RegError("PKG0001", "insecure HTTP URL refused: " + Shown(url));
    }
    return out;
}

auto ParseHeaderLine(std::string_view line, std::map<std::string, std::string>& headers) -> void
{
    if (!line.empty() && line.back() == '\r')
    {
        line.remove_suffix(1);
    }
    if (line.starts_with("HTTP/"))
    {
        headers.clear();
        return;
    }
    const auto k_Colon = line.find(':');
    if (k_Colon == std::string_view::npos)
    {
        return;
    }
    std::string key = AsciiLower(TrimSv(line.substr(0, k_Colon)));
    std::string val(TrimSv(line.substr(k_Colon + 1)));
    if (key.empty())
    {
        return;
    }
    if (key == "cache-control")
    {
        const auto k_It = headers.find(key);
        if (k_It != headers.end() && !k_It->second.empty())
        {
            k_It->second += ", ";
            k_It->second += val;
            return;
        }
    }
    headers[std::move(key)] = std::move(val);
}

#ifdef _WIN32
auto ParseUint64Strict(std::string_view s) -> std::optional<uint64_t>
{
    s = TrimSv(s);
    if (s.empty())
    {
        return std::nullopt;
    }
    uint64_t val = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (k_Ec != std::errc{} || k_Ptr != s.data() + s.size())
    {
        return std::nullopt;
    }
    return val;
}
#endif

auto HasUserAgent(const std::vector<std::pair<std::string, std::string>>& headers) -> bool
{
    return std::any_of(headers.begin(), headers.end(),
                       [](const auto& kv)
                       {
                           return AsciiLower(kv.first) == "user-agent";
                       });
}

#ifndef _WIN32
auto HasHeaderName(const std::vector<std::pair<std::string, std::string>>& headers, std::string_view lowerName) -> bool
{
    return std::any_of(headers.begin(), headers.end(),
                       [lowerName](const auto& kv)
                       {
                           return AsciiLower(kv.first) == lowerName;
                       });
}
#endif

auto IsRedirectStatus(int status) -> bool
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// Detects RFC 3986 scheme prefix: [A-Za-z][A-Za-z0-9+.-]*:
auto StartsWithUriScheme(std::string_view s) -> bool
{
    if (s.empty())
    {
        return false;
    }
    const auto k_First = static_cast<unsigned char>(s.front());
    if (!std::isalpha(k_First))
    {
        return false;
    }
    for (size_t i = 1; i < s.size(); ++i)
    {
        const char k_C = s[i];
        if (k_C == ':')
        {
            return true;
        }
        const auto k_B = static_cast<unsigned char>(k_C);
        if (!std::isalnum(k_B) && k_C != '+' && k_C != '-' && k_C != '.')
        {
            return false;
        }
    }
    return false;
}

auto ResolveRedirectUrl(const ParsedUrl& base, std::string_view location) -> std::string
{
    location = TrimSv(location);
    if (StartsWithUriScheme(location))
    {
        // Preserve full URI (including non-http/uppercase schemes) so ParseUrlStrict validates it.
        return std::string(location);
    }
    if (location.starts_with("//"))
    {
        return base.m_Scheme + ":" + std::string(location);
    }
    std::string origin = base.m_Scheme + "://" + base.m_AuthorityHost;
    const bool k_DefaultPort =
        (base.m_Scheme == "https" && base.m_Port == 443) || (base.m_Scheme == "http" && base.m_Port == 80);
    if (!k_DefaultPort)
    {
        origin += ":" + std::to_string(base.m_Port);
    }
    if (location.starts_with('/'))
    {
        return origin + std::string(location);
    }
    std::string_view basePath = base.m_PathAndQuery;
    if (const auto k_Q = basePath.find('?'); k_Q != std::string_view::npos)
    {
        basePath = basePath.substr(0, k_Q);
    }
    const auto k_LastSlash = basePath.rfind('/');
    const std::string_view k_Dir = k_LastSlash == std::string_view::npos ? "/" : basePath.substr(0, k_LastSlash + 1);
    return origin + std::string(k_Dir) + std::string(location);
}

// ============================================================================
// Windows WinHTTP Persistent Connection Pool
// ============================================================================
#ifdef _WIN32

auto HasProxyForbiddenChars(std::string_view s) -> bool
{
    for (const char k_C : s)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B <= 0x20 || k_B == 0x7f || k_C == ';')
        {
            return true;
        }
    }
    return false;
}

auto Utf8ToWide(std::string_view s) -> std::expected<std::wstring, Error>
{
    if (s.empty())
    {
        return std::wstring{};
    }
    const int k_Len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (k_Len <= 0)
    {
        return RegError("PKG0001", "invalid UTF-8 string in HTTP request");
    }
    std::wstring out(static_cast<size_t>(k_Len), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), k_Len) <= 0)
    {
        return RegError("PKG0001", "failed to convert UTF-8 string for HTTP request");
    }
    return out;
}

auto WideToUtf8(std::wstring_view ws) -> std::string
{
    if (ws.empty())
    {
        return {};
    }
    const int k_Len =
        WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (k_Len <= 0)
    {
        return {};
    }
    std::string out(static_cast<size_t>(k_Len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), k_Len, nullptr, nullptr);
    return out;
}

auto GetEnvEither(const char* upper, const char* lower) -> std::optional<std::string>
{
    if (const auto k_U = TryEnvironmentValue(upper); k_U && *k_U && !(*k_U)->empty())
    {
        return **k_U;
    }
    if (const auto k_L = TryEnvironmentValue(lower); k_L && *k_L && !(*k_L)->empty())
    {
        return **k_L;
    }
    return std::nullopt;
}

auto HostMatchesNoProxy(std::string_view lowerHost, uint16_t port, std::string_view noProxy) -> bool
{
    const std::string k_HostPort = std::string(lowerHost) + ":" + std::to_string(port);
    size_t pos = 0;
    while (pos <= noProxy.size())
    {
        size_t comma = noProxy.find(',', pos);
        if (comma == std::string_view::npos)
        {
            comma = noProxy.size();
        }
        std::string item = AsciiLower(TrimSv(noProxy.substr(pos, comma - pos)));
        pos = comma + 1;
        if (item.empty())
        {
            continue;
        }
        if (item == "*")
        {
            return true;
        }
        if (item == lowerHost || item == k_HostPort)
        {
            return true;
        }
        if (item.front() == '.')
        {
            const std::string_view k_Bare = std::string_view(item).substr(1);
            if (lowerHost == k_Bare || lowerHost.ends_with(item))
            {
                return true;
            }
        }
        else if (lowerHost.size() > item.size() && lowerHost.ends_with(item) &&
                 lowerHost[lowerHost.size() - item.size() - 1] == '.')
        {
            return true;
        }
    }
    return false;
}

struct ProxyConfig
{
    bool m_Override = false;
    bool m_Bypass = false;
    std::string m_HostPort;
    std::string m_Username;
    std::string m_Password;
};

auto ResolveEnvProxy(const ParsedUrl& target) -> ProxyConfig
{
    ProxyConfig cfg;
    if (IsLoopbackHost(target.m_Host))
    {
        cfg.m_Override = true;
        cfg.m_Bypass = true;
        return cfg;
    }
    if (const auto k_NoProxy = GetEnvEither("NO_PROXY", "no_proxy"))
    {
        if (HostMatchesNoProxy(target.m_Host, target.m_Port, *k_NoProxy))
        {
            cfg.m_Override = true;
            cfg.m_Bypass = true;
            return cfg;
        }
    }
    std::optional<std::string> rawProxy;
    if (target.m_Scheme == "https")
    {
        rawProxy = GetEnvEither("HTTPS_PROXY", "https_proxy");
        if (!rawProxy)
        {
            rawProxy = GetEnvEither("ALL_PROXY", "all_proxy");
        }
    }
    else
    {
        rawProxy = GetEnvEither("HTTP_PROXY", "http_proxy");
        if (!rawProxy)
        {
            rawProxy = GetEnvEither("ALL_PROXY", "all_proxy");
        }
    }
    if (!rawProxy)
    {
        return cfg;
    }
    std::string_view sv = TrimSv(*rawProxy);
    if (sv.empty() || HasProxyForbiddenChars(sv))
    {
        return cfg;
    }
    if (const auto k_SchemeEnd = sv.find("://"); k_SchemeEnd != std::string_view::npos)
    {
        const std::string k_Scheme = AsciiLower(sv.substr(0, k_SchemeEnd));
        if (k_Scheme != "http")
        {
            return cfg;
        }
        sv = sv.substr(k_SchemeEnd + 3);
    }
    else if (StartsWithUriScheme(sv))
    {
        // Reject opaque non-authority schemes (e.g. socks5:host) while allowing host:port.
        const auto k_Colon = sv.find(':');
        const std::string_view k_AfterColon = sv.substr(k_Colon + 1);
        const bool k_IsNumericPort = !k_AfterColon.empty() && std::all_of(k_AfterColon.begin(), k_AfterColon.end(),
                                                                          [](char c)
                                                                          {
                                                                              return c >= '0' && c <= '9';
                                                                          });
        if (!k_IsNumericPort)
        {
            return cfg;
        }
    }
    while (!sv.empty() && sv.back() == '/')
    {
        sv.remove_suffix(1);
    }
    if (const auto k_Slash = sv.find('/'); k_Slash != std::string_view::npos)
    {
        sv = sv.substr(0, k_Slash);
    }
    if (const auto k_At = sv.rfind('@'); k_At != std::string_view::npos)
    {
        const std::string_view k_Creds = sv.substr(0, k_At);
        sv = sv.substr(k_At + 1);
        if (const auto k_Colon = k_Creds.find(':'); k_Colon != std::string_view::npos)
        {
            cfg.m_Username = std::string(k_Creds.substr(0, k_Colon));
            cfg.m_Password = std::string(k_Creds.substr(k_Colon + 1));
        }
        else
        {
            cfg.m_Username = std::string(k_Creds);
        }
    }
    if (!sv.empty() && !HasProxyForbiddenChars(sv))
    {
        cfg.m_Override = true;
        cfg.m_HostPort = std::string(sv);
    }
    return cfg;
}

auto FormatWinHttpError(DWORD err) -> std::string
{
    std::array<wchar_t, 512> msgBuf{};
    const DWORD k_Flags = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_IGNORE_INSERTS;
    const HMODULE k_WinHttpMod = GetModuleHandleW(L"winhttp.dll");
    const DWORD k_Len =
        FormatMessageW(k_Flags, k_WinHttpMod, err, 0, msgBuf.data(), static_cast<DWORD>(msgBuf.size()), nullptr);
    if (k_Len > 0)
    {
        return std::string(TrimSv(WideToUtf8(std::wstring_view(msgBuf.data(), k_Len))));
    }
    return "WinHTTP error " + std::to_string(err);
}

auto IsTransientWinHttpError(DWORD err) -> bool
{
    switch (err)
    {
    case ERROR_WINHTTP_TIMEOUT:
    case ERROR_WINHTTP_CONNECTION_ERROR:
    case ERROR_WINHTTP_CANNOT_CONNECT:
    case ERROR_WINHTTP_RESEND_REQUEST:
    case ERROR_WINHTTP_INVALID_SERVER_RESPONSE:
        return true;
    default:
        return false;
    }
}

struct WinHttpHandle
{
    HINTERNET m_Handle = nullptr;
    explicit WinHttpHandle(HINTERNET h = nullptr) noexcept : m_Handle(h)
    {
    }
    ~WinHttpHandle() noexcept
    {
        if (m_Handle != nullptr)
        {
            WinHttpCloseHandle(m_Handle);
        }
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    auto operator=(const WinHttpHandle&) -> WinHttpHandle& = delete;
    WinHttpHandle(WinHttpHandle&& other) noexcept : m_Handle(std::exchange(other.m_Handle, nullptr))
    {
    }
    auto operator=(WinHttpHandle&& other) noexcept -> WinHttpHandle&
    {
        if (this != &other)
        {
            if (m_Handle != nullptr)
            {
                WinHttpCloseHandle(m_Handle);
            }
            m_Handle = std::exchange(other.m_Handle, nullptr);
        }
        return *this;
    }
};

struct PooledConn
{
    // Declaration order guarantees m_Conn closes before m_Session when last owner drops.
    std::shared_ptr<WinHttpHandle> m_Session;
    std::shared_ptr<WinHttpHandle> m_Conn;
};

struct PoolEntry
{
    std::shared_ptr<WinHttpHandle> m_Session;
    std::shared_ptr<WinHttpHandle> m_Conn;
    uint64_t m_LastUsed = 0;
};

class WinHttpPool
{
public:
    auto EnsureSession() -> std::expected<std::shared_ptr<WinHttpHandle>, Error>
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mutex);
        if (m_Session && m_Session->m_Handle != nullptr)
        {
            return m_Session;
        }
        const auto k_Agent = Utf8ToWide(DefaultUserAgent());
        if (!k_Agent)
        {
            return std::unexpected(k_Agent.error());
        }
        HINTERNET sess = WinHttpOpen(k_Agent->c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
        if (sess == nullptr)
        {
            const DWORD k_Err = GetLastError();
            return RegError("PKG0002", "WinHttpOpen failed: " + FormatWinHttpError(k_Err));
        }
#ifdef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
#ifdef WINHTTP_PROTOCOL_FLAG_HTTP2
        DWORD httpProto = WINHTTP_PROTOCOL_FLAG_HTTP2;
        (void)WinHttpSetOption(sess, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &httpProto, sizeof(httpProto));
#endif
#endif
#ifdef WINHTTP_OPTION_DECOMPRESSION
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
        (void)WinHttpSetOption(sess, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
#endif
        DWORD secureProto = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
        secureProto |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
        (void)WinHttpSetOption(sess, WINHTTP_OPTION_SECURE_PROTOCOLS, &secureProto, sizeof(secureProto));
        (void)WinHttpSetTimeouts(sess, 15000, 15000, 120000, 120000);
        m_Session = std::make_shared<WinHttpHandle>(sess);
        return m_Session;
    }

    auto AcquireConnection(const ParsedUrl& url) -> std::expected<PooledConn, Error>
    {
        auto sess = EnsureSession();
        if (!sess)
        {
            return std::unexpected(sess.error());
        }
        const std::string k_Key = url.PoolKey();
        {
            const std::lock_guard<std::mutex> k_Lock(m_Mutex);
            const auto k_It = m_Connections.find(k_Key);
            if (k_It != m_Connections.end() && k_It->second.m_Session == *sess)
            {
                k_It->second.m_LastUsed = ++m_Tick;
                return PooledConn{k_It->second.m_Session, k_It->second.m_Conn};
            }
        }
        const auto k_WideHost = Utf8ToWide(url.m_Host);
        if (!k_WideHost)
        {
            return std::unexpected(k_WideHost.error());
        }
        HINTERNET rawConn =
            WinHttpConnect((*sess)->m_Handle, k_WideHost->c_str(), static_cast<INTERNET_PORT>(url.m_Port), 0);
        if (rawConn == nullptr)
        {
            const DWORD k_Err = GetLastError();
            return RegError("PKG0002",
                            "WinHttpConnect failed for " + url.m_AuthorityHost + ": " + FormatWinHttpError(k_Err));
        }
        const auto k_Conn = std::make_shared<WinHttpHandle>(rawConn);
        {
            const std::lock_guard<std::mutex> k_Lock(m_Mutex);
            if (m_Session != *sess)
            {
                // Pool was reset concurrently; return valid self-contained pair without polluting reset pool.
                return PooledConn{*sess, k_Conn};
            }
            if (const auto k_It = m_Connections.find(k_Key);
                k_It != m_Connections.end() && k_It->second.m_Session == *sess)
            {
                k_It->second.m_LastUsed = ++m_Tick;
                return PooledConn{k_It->second.m_Session, k_It->second.m_Conn};
            }
            if (m_Connections.size() >= k_MaxPoolConnections)
            {
                auto oldest = m_Connections.begin();
                for (auto it = m_Connections.begin(); it != m_Connections.end(); ++it)
                {
                    if (it->second.m_LastUsed < oldest->second.m_LastUsed)
                    {
                        oldest = it;
                    }
                }
                m_Connections.erase(oldest);
            }
            m_Connections.emplace(k_Key, PoolEntry{*sess, k_Conn, ++m_Tick});
        }
        return PooledConn{*sess, k_Conn};
    }

    void EvictIfMatch(const std::string& key, const std::shared_ptr<WinHttpHandle>& conn)
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mutex);
        const auto k_It = m_Connections.find(key);
        if (k_It != m_Connections.end() && k_It->second.m_Conn == conn)
        {
            m_Connections.erase(k_It);
        }
    }

    void Reset()
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mutex);
        m_Connections.clear();
        m_Session.reset();
    }

private:
    std::mutex m_Mutex;
    std::shared_ptr<WinHttpHandle> m_Session;
    std::map<std::string, PoolEntry> m_Connections;
    uint64_t m_Tick = 0;
};

auto GlobalWinHttpPool() -> WinHttpPool&
{
    static WinHttpPool pool;
    return pool;
}

auto WinHttpPerformImpl(const NativeHttpRequest& req, bool* outTransient) -> std::expected<NativeHttpResponse, Error>
{
    if (outTransient != nullptr)
    {
        *outTransient = false;
    }
    if (req.m_Method.empty() || HasControlChars(req.m_Method))
    {
        return RegError("PKG0001", "invalid HTTP method");
    }
    if (auto ok = ValidateHeaders(req.m_Headers); !ok)
    {
        return std::unexpected(ok.error());
    }

    std::string currentUrl = req.m_Url;
    std::string currentMethod = req.m_Method;
    std::vector<std::pair<std::string, std::string>> currentHeaders = req.m_Headers;
    if (!HasUserAgent(currentHeaders))
    {
        currentHeaders.emplace_back("User-Agent", DefaultUserAgent());
    }
    const std::vector<uint8_t>* currentBody = req.m_Body;

    auto initialParsed = ParseUrlStrict(currentUrl, req.m_AllowHttpLoopback);
    if (!initialParsed)
    {
        return std::unexpected(initialParsed.error());
    }
    std::string currentOrigin = initialParsed->OriginKey();

    for (int hop = 0;; ++hop)
    {
        auto parsed = ParseUrlStrict(currentUrl, req.m_AllowHttpLoopback);
        if (!parsed)
        {
            return std::unexpected(parsed.error());
        }
        const std::string k_PoolKey = parsed->PoolKey();
        auto connRes = GlobalWinHttpPool().AcquireConnection(*parsed);
        if (!connRes)
        {
            return std::unexpected(connRes.error());
        }
        const PooledConn k_Pooled = std::move(*connRes);
        const std::shared_ptr<WinHttpHandle>& conn = k_Pooled.m_Conn;

        const auto k_WideMethod = Utf8ToWide(currentMethod);
        const auto k_WidePath = Utf8ToWide(parsed->m_PathAndQuery);
        if (!k_WideMethod || !k_WidePath)
        {
            return RegError("PKG0001", "invalid UTF-8 in HTTP request line");
        }
        const DWORD k_OpenFlags = parsed->m_Scheme == "https" ? WINHTTP_FLAG_SECURE : 0;
        const WinHttpHandle k_HReq(WinHttpOpenRequest(conn->m_Handle, k_WideMethod->c_str(), k_WidePath->c_str(),
                                                      nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                      k_OpenFlags));
        if (k_HReq.m_Handle == nullptr)
        {
            const DWORD k_Err = GetLastError();
            GlobalWinHttpPool().EvictIfMatch(k_PoolKey, conn);
            if (outTransient != nullptr)
            {
                *outTransient = IsTransientWinHttpError(k_Err);
            }
            return RegError("PKG0002",
                            "WinHttpOpenRequest failed for " + Shown(currentUrl) + ": " + FormatWinHttpError(k_Err));
        }

        // Disable automatic redirects so we enforce HTTPS-only and cross-origin header stripping per hop.
        DWORD disableFlags = WINHTTP_DISABLE_REDIRECTS;
        (void)WinHttpSetOption(k_HReq.m_Handle, WINHTTP_OPTION_DISABLE_FEATURE, &disableFlags, sizeof(disableFlags));

        const int k_ConnTimeout = static_cast<int>(
            std::min<unsigned>(req.m_ConnectTimeoutMs, static_cast<unsigned>(std::numeric_limits<int>::max())));
        const int k_TotalTimeout = static_cast<int>(
            std::min<unsigned>(req.m_TotalTimeoutMs, static_cast<unsigned>(std::numeric_limits<int>::max())));
        (void)WinHttpSetTimeouts(k_HReq.m_Handle, k_ConnTimeout, k_ConnTimeout, k_TotalTimeout, k_TotalTimeout);

        const ProxyConfig k_Proxy = ResolveEnvProxy(*parsed);
        std::wstring wideProxy;
        std::wstring wideProxyUser;
        std::wstring wideProxyPass;
        if (k_Proxy.m_Override)
        {
            if (k_Proxy.m_Bypass)
            {
                WINHTTP_PROXY_INFO pi{};
                pi.dwAccessType = WINHTTP_ACCESS_TYPE_NO_PROXY;
                (void)WinHttpSetOption(k_HReq.m_Handle, WINHTTP_OPTION_PROXY, &pi, sizeof(pi));
            }
            else if (auto wp = Utf8ToWide(k_Proxy.m_HostPort))
            {
                wideProxy = std::move(*wp);
                WINHTTP_PROXY_INFO pi{};
                pi.dwAccessType = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
                pi.lpszProxy = wideProxy.data();
                (void)WinHttpSetOption(k_HReq.m_Handle, WINHTTP_OPTION_PROXY, &pi, sizeof(pi));
                if (!k_Proxy.m_Username.empty())
                {
                    if (auto wu = Utf8ToWide(k_Proxy.m_Username))
                    {
                        wideProxyUser = std::move(*wu);
                        (void)WinHttpSetOption(k_HReq.m_Handle, WINHTTP_OPTION_PROXY_USERNAME, wideProxyUser.data(),
                                               static_cast<DWORD>(wideProxyUser.size()));
                    }
                }
                if (!k_Proxy.m_Password.empty())
                {
                    if (auto wpw = Utf8ToWide(k_Proxy.m_Password))
                    {
                        wideProxyPass = std::move(*wpw);
                        (void)WinHttpSetOption(k_HReq.m_Handle, WINHTTP_OPTION_PROXY_PASSWORD, wideProxyPass.data(),
                                               static_cast<DWORD>(wideProxyPass.size()));
                    }
                }
            }
        }

        std::string rawHeaders;
        for (const auto& [k_Name, k_Val] : currentHeaders)
        {
            rawHeaders += k_Name;
            rawHeaders += ": ";
            rawHeaders += k_Val;
            rawHeaders += "\r\n";
        }
        const auto k_WideHeaders = Utf8ToWide(rawHeaders);
        if (!k_WideHeaders)
        {
            return std::unexpected(k_WideHeaders.error());
        }

        std::vector<uint8_t> sendBodyBuf;
        LPVOID optData = WINHTTP_NO_REQUEST_DATA;
        DWORD optLen = 0;
        if (currentBody != nullptr && !currentBody->empty())
        {
            if (currentBody->size() > std::numeric_limits<DWORD>::max())
            {
                return RegError("PKG0007", "HTTP request body exceeds WinHTTP size limit");
            }
            sendBodyBuf = *currentBody;
            optData = sendBodyBuf.data();
            optLen = static_cast<DWORD>(sendBodyBuf.size());
        }
        const LPCWSTR k_HdrPtr = k_WideHeaders->empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : k_WideHeaders->c_str();
        const DWORD k_HdrLen = k_WideHeaders->empty() ? DWORD{0} : static_cast<DWORD>(k_WideHeaders->size());

        if (!WinHttpSendRequest(k_HReq.m_Handle, k_HdrPtr, k_HdrLen, optData, optLen, optLen, 0) ||
            !WinHttpReceiveResponse(k_HReq.m_Handle, nullptr))
        {
            const DWORD k_Err = GetLastError();
            GlobalWinHttpPool().EvictIfMatch(k_PoolKey, conn);
            if (outTransient != nullptr)
            {
                *outTransient = IsTransientWinHttpError(k_Err);
            }
            return RegError("PKG0002",
                            "HTTP request failed for " + Shown(currentUrl) + ": " + FormatWinHttpError(k_Err));
        }

        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        if (!WinHttpQueryHeaders(k_HReq.m_Handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX))
        {
            const DWORD k_Err = GetLastError();
            return RegError("PKG0002",
                            "failed to read HTTP status for " + Shown(currentUrl) + ": " + FormatWinHttpError(k_Err));
        }

        NativeHttpResponse resp;
        resp.m_Status = static_cast<int>(statusCode);

        DWORD rawHdrBytes = 0;
        (void)WinHttpQueryHeaders(k_HReq.m_Handle, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                                  nullptr, &rawHdrBytes, WINHTTP_NO_HEADER_INDEX);
        if (rawHdrBytes > 0 && GetLastError() == ERROR_INSUFFICIENT_BUFFER)
        {
            std::vector<wchar_t> hdrBuf((rawHdrBytes / sizeof(wchar_t)) + 1, L'\0');
            if (WinHttpQueryHeaders(k_HReq.m_Handle, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                                    hdrBuf.data(), &rawHdrBytes, WINHTTP_NO_HEADER_INDEX))
            {
                const std::string k_HdrUtf8 =
                    WideToUtf8(std::wstring_view(hdrBuf.data(), rawHdrBytes / sizeof(wchar_t)));
                size_t lineStart = 0;
                while (lineStart < k_HdrUtf8.size())
                {
                    size_t lineEnd = k_HdrUtf8.find('\n', lineStart);
                    if (lineEnd == std::string::npos)
                    {
                        lineEnd = k_HdrUtf8.size();
                    }
                    ParseHeaderLine(std::string_view(k_HdrUtf8).substr(lineStart, lineEnd - lineStart), resp.m_Headers);
                    lineStart = lineEnd + 1;
                }
            }
        }

        const bool k_IsRedirect = IsRedirectStatus(resp.m_Status);
        if (k_IsRedirect && req.m_FollowRedirects)
        {
            const auto k_LocIt = resp.m_Headers.find("location");
            if (k_LocIt != resp.m_Headers.end() && !k_LocIt->second.empty())
            {
                if (hop >= req.m_MaxRedirects)
                {
                    return RegError("PKG0002", "too many redirects for " + Shown(req.m_Url));
                }
                const std::string k_NextUrl = ResolveRedirectUrl(*parsed, k_LocIt->second);
                auto nextParsed = ParseUrlStrict(k_NextUrl, req.m_AllowHttpLoopback);
                if (!nextParsed)
                {
                    return std::unexpected(nextParsed.error());
                }
                // Strip sensitive headers on cross-origin redirect.
                if (nextParsed->OriginKey() != currentOrigin)
                {
                    std::erase_if(currentHeaders,
                                  [](const auto& kv)
                                  {
                                      const std::string k_Key = AsciiLower(kv.first);
                                      return k_Key == "authorization" || k_Key == "cookie";
                                  });
                    currentOrigin = nextParsed->OriginKey();
                }
                // Follow RFC 9110 method semantics on redirect.
                if ((resp.m_Status == 301 || resp.m_Status == 302 || resp.m_Status == 303) && currentMethod != "GET" &&
                    currentMethod != "HEAD")
                {
                    currentMethod = "GET";
                    currentBody = nullptr;
                    std::erase_if(currentHeaders,
                                  [](const auto& kv)
                                  {
                                      const std::string k_Key = AsciiLower(kv.first);
                                      return k_Key == "content-type" || k_Key == "content-length";
                                  });
                }
                currentUrl = k_NextUrl;
                continue;
            }
        }

        // Enforce Content-Length pre-check only when response is not content-encoded (since WinHTTP decompresses).
        const auto k_EncIt = resp.m_Headers.find("content-encoding");
        const bool k_Encoded =
            k_EncIt != resp.m_Headers.end() && !k_EncIt->second.empty() && AsciiLower(k_EncIt->second) != "identity";
        if (!k_Encoded && currentMethod != "HEAD")
        {
            if (const auto k_ClIt = resp.m_Headers.find("content-length"); k_ClIt != resp.m_Headers.end())
            {
                if (const auto k_Cl = ParseUint64Strict(k_ClIt->second); k_Cl && *k_Cl > req.m_MaxDownloadBytes)
                {
                    return RegError("PKG0007", "response exceeds size limit for " + Shown(currentUrl));
                }
            }
        }

        if (currentMethod == "HEAD" || resp.m_Status == 204 || resp.m_Status == 304)
        {
            if (!req.m_OutputPath.empty())
            {
                const std::ofstream k_Out(req.m_OutputPath,
                                          static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                          static_cast<unsigned>(std::ios::trunc)));
                (void)k_Out;
            }
            return resp;
        }

        std::ofstream fileOut;
        if (!req.m_OutputPath.empty())
        {
            fileOut.open(req.m_OutputPath, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                           static_cast<unsigned>(std::ios::trunc)));
            if (!fileOut)
            {
                return RegError("PKG0002", "cannot open output file: " + req.m_OutputPath.string());
            }
        }

        std::array<char, k_ReadChunkBytes> buf{};
        size_t totalRead = 0;
        for (;;)
        {
            DWORD bytesRead = 0;
            if (!WinHttpReadData(k_HReq.m_Handle, buf.data(), static_cast<DWORD>(buf.size()), &bytesRead))
            {
                const DWORD k_Err = GetLastError();
                GlobalWinHttpPool().EvictIfMatch(k_PoolKey, conn);
                if (fileOut.is_open())
                {
                    fileOut.close();
                    std::error_code rmEc;
                    Fs::remove(req.m_OutputPath, rmEc);
                }
                if (outTransient != nullptr)
                {
                    *outTransient = IsTransientWinHttpError(k_Err);
                }
                return RegError("PKG0002", "failed reading HTTP response for " + Shown(currentUrl) + ": " +
                                               FormatWinHttpError(k_Err));
            }
            if (bytesRead == 0)
            {
                break;
            }
            if (bytesRead > req.m_MaxDownloadBytes || totalRead > req.m_MaxDownloadBytes - bytesRead)
            {
                if (fileOut.is_open())
                {
                    fileOut.close();
                    std::error_code rmEc;
                    Fs::remove(req.m_OutputPath, rmEc);
                }
                return RegError("PKG0007", "response exceeds size limit for " + Shown(currentUrl));
            }
            totalRead += static_cast<size_t>(bytesRead);
            if (fileOut.is_open())
            {
                fileOut.write(buf.data(), static_cast<std::streamsize>(bytesRead));
                if (!fileOut)
                {
                    fileOut.close();
                    std::error_code rmEc;
                    Fs::remove(req.m_OutputPath, rmEc);
                    return RegError("PKG0002", "failed writing response to " + req.m_OutputPath.string());
                }
            }
            else
            {
                resp.m_Body.reserve(resp.m_Body.size() + static_cast<size_t>(bytesRead));
                for (DWORD i = 0; i < bytesRead; ++i)
                {
                    resp.m_Body.push_back(static_cast<uint8_t>(static_cast<unsigned char>(buf[i])));
                }
            }
        }
        if (fileOut.is_open())
        {
            fileOut.flush();
            if (!fileOut)
            {
                fileOut.close();
                std::error_code rmEc;
                Fs::remove(req.m_OutputPath, rmEc);
                return RegError("PKG0002", "failed flushing response to " + req.m_OutputPath.string());
            }
            fileOut.close();
        }
        return resp;
    }
}

#else

// ============================================================================
// POSIX Dynamically Loaded libcurl Persistent Connection Pool
// ============================================================================

struct CurlEasy;
struct CurlSlist;

constexpr long k_CurlGlobalDefault = 3L;
constexpr long k_CurlHttpVersion2Tls = 4L;
constexpr unsigned long k_CurlProtoHttp = 1UL << 0U;
constexpr unsigned long k_CurlProtoHttps = 1UL << 1U;

constexpr int k_CurleOk = 0;
constexpr int k_CurleCouldntConnect = 7;
constexpr int k_CurleHttp2 = 16;
constexpr int k_CurlePartialFile = 18;
constexpr int k_CurleOperationTimedout = 28;
constexpr int k_CurleGotNothing = 52;
constexpr int k_CurleSendError = 55;
constexpr int k_CurleRecvError = 56;
constexpr int k_CurleFilesizeExceeded = 63;
constexpr int k_CurleHttp2Stream = 92;

constexpr int k_CurlOptWriteData = 10001;
constexpr int k_CurlOptUrl = 10002;
constexpr int k_CurlOptPostFields = 10015;
constexpr int k_CurlOptHttpHeader = 10023;
constexpr int k_CurlOptHeaderData = 10029;
constexpr int k_CurlOptCustomRequest = 10036;
constexpr int k_CurlOptAcceptEncoding = 10102;
constexpr int k_CurlOptWriteFunction = 20011;
constexpr int k_CurlOptHeaderFunction = 20079;
constexpr int k_CurlOptNoBody = 44;
constexpr int k_CurlOptFollowLocation = 52;
constexpr int k_CurlOptHttpVersion = 84;
constexpr int k_CurlOptNoSignal = 99;
constexpr int k_CurlOptTimeoutMs = 155;
constexpr int k_CurlOptConnectTimeoutMs = 156;
constexpr int k_CurlOptProtocols = 181;
constexpr int k_CurlOptRedirProtocols = 182;
constexpr int k_CurlOptMaxFilesizeLarge = 30117;
constexpr int k_CurlOptPostFieldSizeLarge = 30120;

constexpr int k_CurlInfoResponseCode = 0x200002;

using CurlGlobalInitFn = int (*)(long);
using CurlEasyInitFn = CurlEasy* (*)();
using CurlEasySetoptFn = int (*)(CurlEasy*, int, ...);
using CurlEasyPerformFn = int (*)(CurlEasy*);
using CurlEasyGetinfoFn = int (*)(CurlEasy*, int, ...);
using CurlEasyResetFn = void (*)(CurlEasy*);
using CurlEasyCleanupFn = void (*)(CurlEasy*);
using CurlEasyStrerrorFn = const char* (*)(int);
using CurlSlistAppendFn = CurlSlist* (*)(CurlSlist*, const char*);
using CurlSlistFreeAllFn = void (*)(CurlSlist*);

template <typename Fn>
auto LoadSym(void* dl, const char* name, Fn& out) -> bool
{
    const void* sym = dlsym(dl, name);
    if (sym == nullptr)
    {
        return false;
    }
    static_assert(sizeof(Fn) == sizeof(sym));
    std::array<std::byte, sizeof(Fn)> raw{};
    std::memcpy(raw.data(), static_cast<const void*>(&sym), sizeof(raw));
    std::memcpy(static_cast<void*>(&out), raw.data(), sizeof(raw));
    return true;
}

auto IsTransientCurlError(int code) -> bool
{
    switch (code)
    {
    case k_CurleCouldntConnect:
    case k_CurleHttp2:
    case k_CurlePartialFile:
    case k_CurleOperationTimedout:
    case k_CurleGotNothing:
    case k_CurleSendError:
    case k_CurleRecvError:
    case k_CurleHttp2Stream:
        return true;
    default:
        return false;
    }
}

struct CurlApi
{
    void* m_Dl = nullptr;
    bool m_Loaded = false;
    CurlGlobalInitFn m_GlobalInit = nullptr;
    CurlEasyInitFn m_EasyInit = nullptr;
    CurlEasySetoptFn m_EasySetopt = nullptr;
    CurlEasyPerformFn m_EasyPerform = nullptr;
    CurlEasyGetinfoFn m_EasyGetinfo = nullptr;
    CurlEasyResetFn m_EasyReset = nullptr;
    CurlEasyCleanupFn m_EasyCleanup = nullptr;
    CurlEasyStrerrorFn m_EasyStrerror = nullptr;
    CurlSlistAppendFn m_SlistAppend = nullptr;
    CurlSlistFreeAllFn m_SlistFreeAll = nullptr;

    CurlApi()
    {
#ifdef __APPLE__
        constexpr std::array<const char*, 2> k_Libs = {"libcurl.4.dylib", "libcurl.dylib"};
#else
        constexpr std::array<const char*, 2> k_Libs = {"libcurl.so.4", "libcurl.so"};
#endif
        for (const char* lib : k_Libs)
        {
            m_Dl = dlopen(lib, static_cast<int>(static_cast<unsigned>(RTLD_LAZY) | static_cast<unsigned>(RTLD_LOCAL)));
            if (m_Dl != nullptr)
            {
                break;
            }
        }
        if (m_Dl == nullptr)
        {
            return;
        }
        const bool k_Ok =
            LoadSym(m_Dl, "curl_global_init", m_GlobalInit) && LoadSym(m_Dl, "curl_easy_init", m_EasyInit) &&
            LoadSym(m_Dl, "curl_easy_setopt", m_EasySetopt) && LoadSym(m_Dl, "curl_easy_perform", m_EasyPerform) &&
            LoadSym(m_Dl, "curl_easy_getinfo", m_EasyGetinfo) && LoadSym(m_Dl, "curl_easy_reset", m_EasyReset) &&
            LoadSym(m_Dl, "curl_slist_append", m_SlistAppend) && LoadSym(m_Dl, "curl_slist_free_all", m_SlistFreeAll);
        (void)LoadSym(m_Dl, "curl_easy_cleanup", m_EasyCleanup);
        (void)LoadSym(m_Dl, "curl_easy_strerror", m_EasyStrerror);
        if (!k_Ok)
        {
            return;
        }
        if (m_GlobalInit(k_CurlGlobalDefault) != k_CurleOk)
        {
            return;
        }
        m_Loaded = true;
    }
};

auto GetCurlApi() -> const CurlApi&
{
    static const CurlApi k_Api;
    return k_Api;
}

class CurlHandlePool
{
public:
    auto Acquire() -> CurlEasy*
    {
        const CurlApi& api = GetCurlApi();
        if (!api.m_Loaded)
        {
            return nullptr;
        }
        if (m_Handle == nullptr)
        {
            m_Handle = api.m_EasyInit();
        }
        return m_Handle;
    }

    auto Mutex() -> std::mutex&
    {
        return m_Mutex;
    }

    void Reset()
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mutex);
        const CurlApi& api = GetCurlApi();
        if (m_Handle != nullptr && api.m_EasyCleanup != nullptr)
        {
            api.m_EasyCleanup(m_Handle);
            m_Handle = nullptr;
        }
    }

private:
    std::mutex m_Mutex;
    CurlEasy* m_Handle = nullptr;
};

auto GlobalCurlPool() -> CurlHandlePool&
{
    static CurlHandlePool pool;
    return pool;
}

struct CurlTransferCtx
{
    const CurlApi* m_Api = nullptr;
    CurlEasy* m_Handle = nullptr;
    NativeHttpResponse* m_Resp = nullptr;
    std::filesystem::path m_OutputPath;
    std::ofstream m_FileOut;
    size_t m_MaxBytes = 0;
    size_t m_TotalBytes = 0;
    bool m_FollowRedirects = false;
    bool m_ExceededLimit = false;
    bool m_WriteFailed = false;
};

auto ClampCurlOffT(size_t value) -> int64_t
{
    return static_cast<int64_t>(std::min<size_t>(value, static_cast<size_t>(std::numeric_limits<int64_t>::max())));
}

auto CurlHeaderCallback(const char* buffer, size_t size, size_t nitems, void* userdata) -> size_t
{
    const size_t k_Total = size * nitems;
    auto* ctx = static_cast<CurlTransferCtx*>(userdata);
    ParseHeaderLine(std::string_view(buffer, k_Total), ctx->m_Resp->m_Headers);
    return k_Total;
}

auto CurlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t
{
    const size_t k_Total = size * nmemb;
    auto* ctx = static_cast<CurlTransferCtx*>(userdata);
    if (k_Total == 0)
    {
        return 0;
    }
    long status = 0;
    if (ctx->m_FollowRedirects &&
        ctx->m_Api->m_EasyGetinfo(ctx->m_Handle, k_CurlInfoResponseCode, &status) == k_CurleOk &&
        IsRedirectStatus(static_cast<int>(status)))
    {
        // Discard redirect response bodies while following redirects so they neither hit output file nor count
        // against size limit.
        return k_Total;
    }
    if (k_Total > ctx->m_MaxBytes || ctx->m_TotalBytes > ctx->m_MaxBytes - k_Total)
    {
        ctx->m_ExceededLimit = true;
        return 0;
    }
    ctx->m_TotalBytes += k_Total;
    if (!ctx->m_OutputPath.empty())
    {
        if (!ctx->m_FileOut.is_open())
        {
            ctx->m_FileOut.open(ctx->m_OutputPath,
                                static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                static_cast<unsigned>(std::ios::trunc)));
            if (!ctx->m_FileOut)
            {
                ctx->m_WriteFailed = true;
                return 0;
            }
        }
        ctx->m_FileOut.write(ptr, static_cast<std::streamsize>(k_Total));
        if (!ctx->m_FileOut)
        {
            ctx->m_WriteFailed = true;
            return 0;
        }
    }
    else
    {
        ctx->m_Resp->m_Body.reserve(ctx->m_Resp->m_Body.size() + k_Total);
        for (size_t i = 0; i < k_Total; ++i)
        {
            ctx->m_Resp->m_Body.push_back(static_cast<uint8_t>(static_cast<unsigned char>(ptr[i])));
        }
    }
    return k_Total;
}

auto CurlPerformImpl(const NativeHttpRequest& req, bool* outTransient) -> std::expected<NativeHttpResponse, Error>
{
    if (outTransient != nullptr)
    {
        *outTransient = false;
    }
    const CurlApi& api = GetCurlApi();
    if (!api.m_Loaded)
    {
        return RegError("PKG0002", "libcurl is not available on this system");
    }
    if (req.m_Method.empty() || HasControlChars(req.m_Method))
    {
        return RegError("PKG0001", "invalid HTTP method");
    }
    if (auto ok = ValidateHeaders(req.m_Headers); !ok)
    {
        return std::unexpected(ok.error());
    }

    std::string currentUrl = req.m_Url;
    std::string currentMethod = req.m_Method;
    std::vector<std::pair<std::string, std::string>> currentHeaders = req.m_Headers;
    if (!HasUserAgent(currentHeaders))
    {
        currentHeaders.emplace_back("User-Agent", DefaultUserAgent());
    }
    const std::vector<uint8_t>* currentBody = req.m_Body;

    auto initialParsed = ParseUrlStrict(currentUrl, req.m_AllowHttpLoopback);
    if (!initialParsed)
    {
        return std::unexpected(initialParsed.error());
    }
    std::string currentOrigin = initialParsed->OriginKey();

    const std::lock_guard<std::mutex> k_Lock(GlobalCurlPool().Mutex());
    CurlEasy* handle = GlobalCurlPool().Acquire();
    if (handle == nullptr)
    {
        return RegError("PKG0002", "curl_easy_init failed");
    }

    for (int hop = 0;; ++hop)
    {
        auto parsed = ParseUrlStrict(currentUrl, req.m_AllowHttpLoopback);
        if (!parsed)
        {
            return std::unexpected(parsed.error());
        }

        api.m_EasyReset(handle);

        // Disable automatic redirects so every hop enforces HTTPS-or-loopback, strips sensitive
        // headers cross-origin, and converts 301/302/303 non-GET/HEAD requests to GET.
        const long k_Protos = static_cast<long>((parsed->m_Scheme == "http" && req.m_AllowHttpLoopback)
                                                    ? (k_CurlProtoHttp | k_CurlProtoHttps)
                                                    : k_CurlProtoHttps);
        api.m_EasySetopt(handle, k_CurlOptUrl, currentUrl.c_str());
        api.m_EasySetopt(handle, k_CurlOptCustomRequest, currentMethod.c_str());
        api.m_EasySetopt(handle, k_CurlOptHttpVersion, k_CurlHttpVersion2Tls);
        api.m_EasySetopt(handle, k_CurlOptAcceptEncoding, "gzip");
        api.m_EasySetopt(handle, k_CurlOptNoSignal, 1L);
        api.m_EasySetopt(handle, k_CurlOptFollowLocation, 0L);
        api.m_EasySetopt(handle, k_CurlOptProtocols, k_Protos);
        api.m_EasySetopt(handle, k_CurlOptRedirProtocols, static_cast<long>(k_CurlProtoHttps));
        api.m_EasySetopt(handle, k_CurlOptConnectTimeoutMs, static_cast<long>(req.m_ConnectTimeoutMs));
        api.m_EasySetopt(handle, k_CurlOptTimeoutMs, static_cast<long>(req.m_TotalTimeoutMs));
        api.m_EasySetopt(handle, k_CurlOptMaxFilesizeLarge, ClampCurlOffT(req.m_MaxDownloadBytes));

        if (currentMethod == "HEAD")
        {
            api.m_EasySetopt(handle, k_CurlOptNoBody, 1L);
        }
        if (currentBody != nullptr)
        {
            const void* const k_BodyPtr =
                currentBody->empty() ? static_cast<const void*>("") : static_cast<const void*>(currentBody->data());
            api.m_EasySetopt(handle, k_CurlOptPostFields, k_BodyPtr);
            api.m_EasySetopt(handle, k_CurlOptPostFieldSizeLarge, ClampCurlOffT(currentBody->size()));
        }

        CurlSlist* slist = nullptr;
        for (const auto& [k_Name, k_Val] : currentHeaders)
        {
            std::string line = k_Name;
            line += ": ";
            line += k_Val;
            slist = api.m_SlistAppend(slist, line.c_str());
        }
        if (currentBody != nullptr && !HasHeaderName(currentHeaders, "expect"))
        {
            slist = api.m_SlistAppend(slist, "Expect:");
        }
        if (slist != nullptr)
        {
            api.m_EasySetopt(handle, k_CurlOptHttpHeader, slist);
        }

        NativeHttpResponse resp;
        CurlTransferCtx ctx;
        ctx.m_Api = &api;
        ctx.m_Handle = handle;
        ctx.m_Resp = &resp;
        ctx.m_OutputPath = req.m_OutputPath;
        ctx.m_MaxBytes = req.m_MaxDownloadBytes;
        ctx.m_FollowRedirects = req.m_FollowRedirects;

        api.m_EasySetopt(handle, k_CurlOptHeaderFunction, &CurlHeaderCallback);
        api.m_EasySetopt(handle, k_CurlOptHeaderData, &ctx);
        api.m_EasySetopt(handle, k_CurlOptWriteFunction, &CurlWriteCallback);
        api.m_EasySetopt(handle, k_CurlOptWriteData, &ctx);

        const int k_Res = api.m_EasyPerform(handle);
        if (slist != nullptr)
        {
            api.m_SlistFreeAll(slist);
        }

        if (ctx.m_FileOut.is_open())
        {
            ctx.m_FileOut.flush();
            if (!ctx.m_FileOut)
            {
                ctx.m_WriteFailed = true;
            }
            ctx.m_FileOut.close();
        }

        if (ctx.m_ExceededLimit || k_Res == k_CurleFilesizeExceeded)
        {
            if (!req.m_OutputPath.empty())
            {
                std::error_code rmEc;
                Fs::remove(req.m_OutputPath, rmEc);
            }
            return RegError("PKG0007", "response exceeds size limit for " + Shown(currentUrl));
        }
        if (ctx.m_WriteFailed)
        {
            if (!req.m_OutputPath.empty())
            {
                std::error_code rmEc;
                Fs::remove(req.m_OutputPath, rmEc);
            }
            return RegError("PKG0002", "failed writing response to " + req.m_OutputPath.string());
        }
        if (k_Res != k_CurleOk)
        {
            if (!req.m_OutputPath.empty())
            {
                std::error_code rmEc;
                Fs::remove(req.m_OutputPath, rmEc);
            }
            if (outTransient != nullptr)
            {
                *outTransient = IsTransientCurlError(k_Res);
            }
            const char* errText = api.m_EasyStrerror != nullptr ? api.m_EasyStrerror(k_Res) : "libcurl transfer error";
            return RegError("PKG0002", "HTTP request failed for " + Shown(currentUrl) + ": " +
                                           (errText != nullptr ? errText : ""));
        }

        long status = 0;
        api.m_EasyGetinfo(handle, k_CurlInfoResponseCode, &status);
        resp.m_Status = static_cast<int>(status);

        if (IsRedirectStatus(resp.m_Status) && req.m_FollowRedirects)
        {
            const auto k_LocIt = resp.m_Headers.find("location");
            if (k_LocIt != resp.m_Headers.end() && !k_LocIt->second.empty())
            {
                if (hop >= req.m_MaxRedirects)
                {
                    if (!req.m_OutputPath.empty())
                    {
                        std::error_code rmEc;
                        Fs::remove(req.m_OutputPath, rmEc);
                    }
                    return RegError("PKG0002", "too many redirects for " + Shown(req.m_Url));
                }
                const std::string k_NextUrl = ResolveRedirectUrl(*parsed, k_LocIt->second);
                auto nextParsed = ParseUrlStrict(k_NextUrl, req.m_AllowHttpLoopback);
                if (!nextParsed)
                {
                    return std::unexpected(nextParsed.error());
                }
                if (nextParsed->OriginKey() != currentOrigin)
                {
                    std::erase_if(currentHeaders,
                                  [](const auto& kv)
                                  {
                                      const std::string k_Key = AsciiLower(kv.first);
                                      return k_Key == "authorization" || k_Key == "cookie";
                                  });
                    currentOrigin = nextParsed->OriginKey();
                }
                if ((resp.m_Status == 301 || resp.m_Status == 302 || resp.m_Status == 303) && currentMethod != "GET" &&
                    currentMethod != "HEAD")
                {
                    currentMethod = "GET";
                    currentBody = nullptr;
                    std::erase_if(currentHeaders,
                                  [](const auto& kv)
                                  {
                                      const std::string k_Key = AsciiLower(kv.first);
                                      return k_Key == "content-type" || k_Key == "content-length";
                                  });
                }
                currentUrl = k_NextUrl;
                continue;
            }
        }

        if (!req.m_OutputPath.empty() && ctx.m_TotalBytes == 0)
        {
            const std::ofstream k_Out(req.m_OutputPath,
                                      static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                      static_cast<unsigned>(std::ios::trunc)));
            if (!k_Out)
            {
                return RegError("PKG0002", "cannot open output file: " + req.m_OutputPath.string());
            }
        }
        return resp;
    }
}

#endif

} // namespace

auto HasExplicitCurlOverride() -> bool
{
    if (const auto k_A = TryEnvironmentValue("AGNI_CURL"); k_A && *k_A && !(*k_A)->empty())
    {
        return true;
    }
    if (const auto k_C = TryEnvironmentValue("CRUX_CURL"); k_C && *k_C && !(*k_C)->empty())
    {
        return true;
    }
    return false;
}

auto NativeHttpAvailable() -> bool
{
#ifdef _WIN32
    return true;
#else
    return GetCurlApi().m_Loaded;
#endif
}

auto NativeHttpPerform(const NativeHttpRequest& req, bool* outTransient) -> std::expected<NativeHttpResponse, Error>
{
#ifdef _WIN32
    return WinHttpPerformImpl(req, outTransient);
#else
    return CurlPerformImpl(req, outTransient);
#endif
}

void NativeHttpResetPool()
{
#ifdef _WIN32
    GlobalWinHttpPool().Reset();
#else
    GlobalCurlPool().Reset();
#endif
}

} // namespace Agni::Project::RegistryInternal
