#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <windows.h>

#include <bcrypt.h>
#include <shellapi.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "RegistrySource.hpp"

#include "DiagnosticRender.hpp"
#include "protocol/Json.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <iostream>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Project
{
namespace
{

using RegistryInternal::BodyErrorHint;
using RegistryInternal::HttpRequest;
using RegistryInternal::JsonTextView;
using RegistryInternal::RegError;
using RegistryInternal::Shown;
using RegistryInternal::UrlDecode;
using RegistryInternal::UrlEncode;
using RegistryInternal::ValidBearerTokenSyntax;

// ---------- Crypto/Random + Base64URL + Browser PKCE Helpers ----------

auto RandomBytes(size_t n) -> std::vector<uint8_t>
{
    std::vector<uint8_t> buf(n, 0);
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0)
    {
        return buf;
    }
#endif
    std::random_device rd;
    for (uint8_t& b : buf)
    {
        b = static_cast<uint8_t>(rd() & 0xFFU);
    }
    return buf;
}

auto Base64urlNopad(const std::vector<uint8_t>& bytes) -> std::string
{
    static constexpr char k_Tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    for (size_t i = 0; i < bytes.size(); i += 3)
    {
        const uint32_t k_B0 = bytes[i];
        const uint32_t k_B1 = (i + 1 < bytes.size()) ? bytes[i + 1] : 0U;
        const uint32_t k_B2 = (i + 2 < bytes.size()) ? bytes[i + 2] : 0U;
        const uint32_t k_V = (k_B0 << 16U) | (k_B1 << 8U) | k_B2;
        out.push_back(k_Tbl[(k_V >> 18U) & 0x3FU]);
        out.push_back(k_Tbl[(k_V >> 12U) & 0x3FU]);
        if (i + 1 < bytes.size())
        {
            out.push_back(k_Tbl[(k_V >> 6U) & 0x3FU]);
        }
        if (i + 2 < bytes.size())
        {
            out.push_back(k_Tbl[k_V & 0x3FU]);
        }
    }
    return out;
}

auto HexDecodeBytes(std::string_view hex) -> std::vector<uint8_t>
{
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    const auto k_Nibble = [](char c) -> uint8_t
    {
        if (c >= '0' && c <= '9')
        {
            return static_cast<uint8_t>(c - '0');
        }
        return static_cast<uint8_t>(10 + (c - 'a'));
    };
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
    {
        out.push_back(static_cast<uint8_t>((static_cast<unsigned>(k_Nibble(hex[i])) << 4U) |
                                           static_cast<unsigned>(k_Nibble(hex[i + 1]))));
    }
    return out;
}

void OpenBrowserUrl(const std::string& url)
{
#ifdef _WIN32
    const auto k_ReadWenv = [](const wchar_t* name) -> std::optional<std::wstring>
    {
        const DWORD k_Need = GetEnvironmentVariableW(name, nullptr, 0);
        if (k_Need == 0)
        {
            return std::nullopt;
        }
        std::wstring buf(k_Need, L'\0');
        const DWORD k_Got = GetEnvironmentVariableW(name, buf.data(), k_Need);
        if (k_Got == 0 || k_Got >= k_Need)
        {
            return std::nullopt;
        }
        buf.resize(k_Got);
        return buf;
    };
    const auto k_SavedAgni = k_ReadWenv(L"AGNI_REGISTRY_TOKEN");
    SetEnvironmentVariableW(L"AGNI_REGISTRY_TOKEN", nullptr);
    const int k_Wlen = MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), nullptr, 0);
    if (k_Wlen > 0)
    {
        std::wstring wurl(static_cast<size_t>(k_Wlen), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), wurl.data(), k_Wlen);
        ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (k_SavedAgni)
    {
        SetEnvironmentVariableW(L"AGNI_REGISTRY_TOKEN", k_SavedAgni->c_str());
    }
#else
#if defined(__APPLE__)
    constexpr const char* k_Opener = "open";
#else
    constexpr const char* k_Opener = "xdg-open";
#endif
    const pid_t k_Pid = fork();
    if (k_Pid == 0)
    {
        const pid_t k_Grand = fork();
        if (k_Grand == 0)
        {
            ::unsetenv("AGNI_REGISTRY_TOKEN");
            execlp(k_Opener, k_Opener, url.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        _exit(k_Grand < 0 ? 1 : 0);
    }
    if (k_Pid > 0)
    {
        int status = 0;
        (void)::waitpid(k_Pid, &status, 0);
    }
#endif
}

} // namespace

auto TryRegistryWhoami(const RegistryConfig& cfg, const std::string& token) -> std::expected<std::string, Error>
{
    if (!ValidBearerTokenSyntax(token))
    {
        return RegError("PKG0001", "registry token must be printable ASCII without whitespace");
    }
    const auto k_Resp = HttpRequest("GET", cfg.m_ApiUrl + "/whoami", {{"Authorization", "Bearer " + token}}, nullptr,
                                    size_t{64} * 1024);
    if (!k_Resp)
    {
        return std::unexpected(k_Resp.error());
    }
    if (k_Resp->m_Status == 401 || k_Resp->m_Status == 403)
    {
        return RegError("PKG0002", "registry token rejected (" + std::to_string(k_Resp->m_Status) +
                                       "): " + BodyErrorHint(*k_Resp));
    }
    if (k_Resp->m_Status != 200)
    {
        return RegError("PKG0002", "failed to verify token at " + cfg.m_ApiUrl + "/whoami (HTTP " +
                                       std::to_string(k_Resp->m_Status) + "): " + BodyErrorHint(*k_Resp));
    }
    auto parsed = Agni::Protocol::TryParseJson(JsonTextView(k_Resp->m_Body));
    if (!parsed.m_Value)
    {
        return std::string("authenticated-user");
    }
    const auto& j = *parsed.m_Value;
    if (const auto* login = j.StringAt("github_login"); login && !login->empty())
    {
        return *login;
    }
    return std::string("authenticated-user");
}

auto TryRegistryLoginBrowser(const RegistryConfig& cfg) -> std::expected<std::string, Error>
{
    const auto k_Verifier = Base64urlNopad(RandomBytes(32));
    const auto k_ShaHex = Agni::Sha256Hex(k_Verifier);
    const auto k_Challenge = Base64urlNopad(HexDecodeBytes(k_ShaHex));
    const auto k_State = Base64urlNopad(RandomBytes(24));

#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        return RegError("PKG0002", "cannot initialize Winsock for browser login callback");
    }
    struct WsaGuard
    {
        ~WsaGuard()
        {
            WSACleanup();
        }
    };
    const WsaGuard k_WsaGuard;
    const SOCKET k_Srv = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (k_Srv == INVALID_SOCKET)
    {
        return RegError("PKG0002", "cannot open loopback socket for browser login");
    }
    struct SockGuard
    {
        SOCKET m_S;
        ~SockGuard()
        {
            if (m_S != INVALID_SOCKET)
            {
                closesocket(m_S);
            }
        }
    };
    const SockGuard k_SrvGuard{k_Srv};
#else
    const int k_Srv = ::socket(AF_INET, SOCK_STREAM, 0);
    if (k_Srv < 0)
    {
        return RegError("PKG0002", "cannot open loopback socket for browser login");
    }
    struct SockGuard
    {
        int m_S;
        ~SockGuard()
        {
            if (m_S >= 0)
            {
                ::close(m_S);
            }
        }
    };
    const SockGuard k_SrvGuard{k_Srv};
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    sockaddr rawAddr{};
    static_assert(sizeof(addr) == sizeof(rawAddr));
    std::memcpy(&rawAddr, &addr, sizeof(rawAddr));
    if (::bind(k_Srv, &rawAddr, sizeof(rawAddr)) != 0 || ::listen(k_Srv, 1) != 0)
    {
        return RegError("PKG0002", "cannot bind loopback listener for browser login");
    }
    socklen_t addrLen = sizeof(rawAddr);
    if (::getsockname(k_Srv, &rawAddr, &addrLen) != 0)
    {
        return RegError("PKG0002", "cannot query loopback port");
    }
    std::memcpy(&addr, &rawAddr, sizeof(addr));
    const uint16_t k_Port = ntohs(addr.sin_port);

    const std::string k_Origin =
        cfg.m_ApiUrl.ends_with("/api/v1") ? cfg.m_ApiUrl.substr(0, cfg.m_ApiUrl.size() - 7) : cfg.m_CanonicalUrl;
    const std::string k_LoginUrl = k_Origin + "/auth/github/start?port=" + std::to_string(k_Port) +
                                   "&code_challenge=" + UrlEncode(k_Challenge) + "&state=" + UrlEncode(k_State);
    std::cerr << "Open this URL to log in:\n  " << Shown(k_LoginUrl) << "\n";
    OpenBrowserUrl(k_LoginUrl);

    // Wait up to 3 minutes for the loopback callback.
#ifdef _WIN32
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(k_Srv, &fds);
    const timeval k_Tv{180, 0};
    if (::select(0, &fds, nullptr, nullptr, &k_Tv) <= 0)
    {
        return RegError("PKG0002", "browser login timed out waiting for OAuth callback");
    }
    const SOCKET k_Cli = ::accept(k_Srv, nullptr, nullptr);
    const SockGuard k_CliGuard{k_Cli};
    if (k_Cli == INVALID_SOCKET)
    {
        return RegError("PKG0002", "failed to accept loopback login callback");
    }
#else
    pollfd pfd{k_Srv, POLLIN, 0};
    if (::poll(&pfd, 1, 180 * 1000) <= 0)
    {
        return RegError("PKG0002", "browser login timed out waiting for OAuth callback");
    }
    const int k_Cli = ::accept(k_Srv, nullptr, nullptr);
    const SockGuard k_CliGuard{k_Cli};
    if (k_Cli < 0)
    {
        return RegError("PKG0002", "failed to accept loopback login callback");
    }
#endif
    std::array<char, 8192> reqBuf{};
#ifdef _WIN32
    const int k_N = ::recv(k_Cli, reqBuf.data(), static_cast<int>(reqBuf.size() - 1), 0);
#else
    const ssize_t k_N = ::recv(k_Cli, reqBuf.data(), reqBuf.size() - 1, 0);
#endif
    const std::string k_ReqStr(k_N > 0 ? reqBuf.data() : "", k_N > 0 ? static_cast<size_t>(k_N) : 0);

    std::string code;
    std::string cbState;
    bool validCb = false;
    const auto k_LineEnd = k_ReqStr.find("\r\n");
    const std::string_view k_ReqLine = k_LineEnd == std::string_view::npos
                                           ? std::string_view(k_ReqStr).substr(0, k_ReqStr.find('\n'))
                                           : std::string_view(k_ReqStr).substr(0, k_LineEnd);
    if (k_ReqLine.starts_with("GET "))
    {
        const auto k_Sp2 = k_ReqLine.find(' ', 4);
        const std::string_view k_Target =
            k_Sp2 == std::string_view::npos ? k_ReqLine.substr(4) : k_ReqLine.substr(4, k_Sp2 - 4);
        const auto k_Qm = k_Target.find('?');
        const std::string_view k_Path = k_Qm == std::string_view::npos ? k_Target : k_Target.substr(0, k_Qm);
        if (k_Path == "/callback" && k_Qm != std::string_view::npos)
        {
            const std::string_view k_Qs = k_Target.substr(k_Qm + 1);
            for (size_t pos = 0; pos <= k_Qs.size();)
            {
                const auto k_Amp = k_Qs.find('&', pos);
                const auto k_Part = k_Qs.substr(pos, k_Amp == std::string_view::npos ? k_Amp : k_Amp - pos);
                const auto k_Eq = k_Part.find('=');
                if (k_Eq != std::string_view::npos)
                {
                    const auto k_K = UrlDecode(k_Part.substr(0, k_Eq));
                    const auto k_V = UrlDecode(k_Part.substr(k_Eq + 1));
                    if (k_K == "code")
                    {
                        code = k_V;
                    }
                    else if (k_K == "state")
                    {
                        cbState = k_V;
                    }
                }
                if (k_Amp == std::string_view::npos)
                {
                    break;
                }
                pos = k_Amp + 1;
            }
            validCb = !code.empty() && cbState == k_State;
        }
    }
    if (!validCb)
    {
        const std::string k_BadHtml = "HTTP/1.1 400 Bad Request\r\nContent-Type: text/html; "
                                      "charset=utf-8\r\nConnection: close\r\n\r\n"
                                      "<html><body><h1>Agni login failed</h1><p>Invalid or "
                                      "mismatched OAuth callback.</p></body></html>";
#ifdef _WIN32
        ::send(k_Cli, k_BadHtml.data(), static_cast<int>(k_BadHtml.size()), 0);
#else
        ::send(k_Cli, k_BadHtml.data(), k_BadHtml.size(), 0);
#endif
        return RegError("PKG0002", "browser login callback failed state verification or lacked code");
    }

    const std::string k_OkHtml =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n"
        "<html><body><h1>Agni login complete</h1><p>You can close this tab.</p></body></html>";
#ifdef _WIN32
    ::send(k_Cli, k_OkHtml.data(), static_cast<int>(k_OkHtml.size()), 0);
#else
    ::send(k_Cli, k_OkHtml.data(), k_OkHtml.size(), 0);
#endif

    auto body = Agni::Protocol::Json::Object();
    body.Set("code", Agni::Protocol::Json::String(code));
    body.Set("code_verifier", Agni::Protocol::Json::String(k_Verifier));
    body.Set("loopback_port", Agni::Protocol::Json::Number(k_Port));
    body.Set("token_name", Agni::Protocol::Json::String("agni-cli"));
    auto scopes = Agni::Protocol::Json::Array();
    scopes.Push(Agni::Protocol::Json::String("publish"));
    scopes.Push(Agni::Protocol::Json::String("yank"));
    scopes.Push(Agni::Protocol::Json::String("owner"));
    body.Set("scopes", std::move(scopes));
    const std::string k_BodyS = body.Dump();
    const std::vector<uint8_t> k_BodyBytes(k_BodyS.begin(), k_BodyS.end());

    const auto k_Ex = HttpRequest("POST", cfg.m_ApiUrl + "/auth/exchange", {{"Content-Type", "application/json"}},
                                  &k_BodyBytes, size_t{64} * 1024);
    if (!k_Ex)
    {
        return std::unexpected(k_Ex.error());
    }
    if (k_Ex->m_Status != 200)
    {
        return RegError("PKG0002",
                        "PKCE exchange failed (HTTP " + std::to_string(k_Ex->m_Status) + "): " + BodyErrorHint(*k_Ex));
    }
    auto parsedOutcome = Agni::Protocol::TryParseJson(JsonTextView(k_Ex->m_Body));
    if (!parsedOutcome.m_Value)
    {
        return RegError("PKG0002", std::string("malformed JSON from registry exchange: ") + parsedOutcome.m_Error);
    }
    const auto& parsed = *parsedOutcome.m_Value;
    const auto* tok = parsed.StringAt("token");
    if (!tok || tok->empty())
    {
        return RegError("PKG0002", "registry exchange response did not contain token");
    }
    if (auto saved = TrySaveRegistryToken(cfg, *tok); !saved)
    {
        return std::unexpected(saved.error());
    }
    if (const auto* login = parsed.StringAt("github_login"); login && !login->empty())
    {
        return *login;
    }
    return TryRegistryWhoami(cfg, *tok);
}

auto TryRegistryLoginDevice(const RegistryConfig& cfg) -> std::expected<std::string, Error>
{
    const std::vector<uint8_t> k_EmptyJson{'{', '}'};
    const auto k_Start = HttpRequest("POST", cfg.m_ApiUrl + "/auth/device/start",
                                     {{"Content-Type", "application/json"}}, &k_EmptyJson, size_t{64} * 1024);
    if (!k_Start)
    {
        return std::unexpected(k_Start.error());
    }
    if (k_Start->m_Status != 200)
    {
        return RegError("PKG0002", "device login start failed (HTTP " + std::to_string(k_Start->m_Status) +
                                       "): " + BodyErrorHint(*k_Start));
    }
    auto sjOutcome = Agni::Protocol::TryParseJson(JsonTextView(k_Start->m_Body));
    if (!sjOutcome.m_Value)
    {
        return RegError("PKG0002", std::string("malformed JSON from registry device flow start: ") + sjOutcome.m_Error);
    }
    const auto& sj = *sjOutcome.m_Value;
    const auto* devCode = sj.StringAt("device_code");
    const auto* userCode = sj.StringAt("user_code");
    const auto* verifyUri = sj.StringAt("verification_uri");
    if (!devCode || !userCode || !verifyUri)
    {
        return RegError("PKG0002", "malformed device flow start response from registry");
    }
    int64_t intervalS = std::clamp<int64_t>(sj.IntegerAt("interval").value_or(5), 1, 300);
    std::cerr << "Visit " << Shown(*verifyUri) << " and enter code: " << Shown(*userCode) << "\n";

    for (int attempt = 0; attempt < 60; ++attempt)
    {
        int64_t waitS = intervalS;
        auto pj = Agni::Protocol::Json::Object();
        pj.Set("device_code", Agni::Protocol::Json::String(*devCode));
        pj.Set("token_name", Agni::Protocol::Json::String("agni-cli"));
        const std::string k_PStr = pj.Dump();
        const std::vector<uint8_t> k_PBytes(k_PStr.begin(), k_PStr.end());

        const auto k_Poll = HttpRequest("POST", cfg.m_ApiUrl + "/auth/device/poll",
                                        {{"Content-Type", "application/json"}}, &k_PBytes, size_t{64} * 1024);
        if (!k_Poll)
        {
            return std::unexpected(k_Poll.error());
        }
        if (k_Poll->m_Status == 200)
        {
            auto resOutcome = Agni::Protocol::TryParseJson(JsonTextView(k_Poll->m_Body));
            if (!resOutcome.m_Value)
            {
                return RegError("PKG0002",
                                std::string("malformed JSON from registry device flow poll: ") + resOutcome.m_Error);
            }
            const auto& res = *resOutcome.m_Value;
            if (const auto* tok = res.StringAt("token"); tok && !tok->empty())
            {
                if (auto saved = TrySaveRegistryToken(cfg, *tok); !saved)
                {
                    return std::unexpected(saved.error());
                }
                if (const auto* login = res.StringAt("github_login"); login && !login->empty())
                {
                    return *login;
                }
                return TryRegistryWhoami(cfg, *tok);
            }
            const auto* status = res.StringAt("status");
            if (!status)
            {
                status = res.StringAt("error");
            }
            if (!status)
            {
                return RegError("PKG0002", "device flow poll failed: " + BodyErrorHint(*k_Poll));
            }
            if (*status == "slow_down")
            {
                intervalS = std::clamp<int64_t>(std::min<int64_t>(intervalS, 295) + 5, 1, 300);
                waitS = intervalS;
            }
            else if (*status == "expired_token" || *status == "access_denied" || *status == "invalid_request")
            {
                return RegError("PKG0002", "device flow login failed (" + *status + "): " + BodyErrorHint(*k_Poll));
            }
            else if (*status != "pending" && *status != "authorization_pending")
            {
                return RegError("PKG0002", "device flow poll failed: " + BodyErrorHint(*k_Poll));
            }
        }
        else if (k_Poll->m_Status == 400)
        {
            const auto k_ResOutcome = Agni::Protocol::TryParseJson(JsonTextView(k_Poll->m_Body));
            const std::string* errCode = nullptr;
            if (k_ResOutcome.m_Value && k_ResOutcome.m_Value->IsObject())
            {
                errCode = k_ResOutcome.m_Value->StringAt("error");
                if (!errCode)
                {
                    errCode = k_ResOutcome.m_Value->StringAt("status");
                }
            }
            if (errCode && (*errCode == "authorization_pending" || *errCode == "pending"))
            {
                // Keep polling at current interval.
            }
            else if (errCode && *errCode == "slow_down")
            {
                intervalS = std::clamp<int64_t>(std::min<int64_t>(intervalS, 295) + 5, 1, 300);
                waitS = intervalS;
            }
            else if (errCode &&
                     (*errCode == "expired_token" || *errCode == "access_denied" || *errCode == "invalid_request"))
            {
                return RegError("PKG0002", "device flow login failed (" + *errCode + "): " + BodyErrorHint(*k_Poll));
            }
            else
            {
                return RegError("PKG0002", "device flow poll failed (HTTP 400): " + BodyErrorHint(*k_Poll));
            }
        }
        else if (k_Poll->m_Status == 429)
        {
            const int64_t k_RetryAfter = RegistryInternal::ParseRetryAfterSeconds(k_Poll->m_Headers).value_or(5);
            waitS = std::max<int64_t>(1, k_RetryAfter);
        }
        else if (k_Poll->m_Status != 202 && k_Poll->m_Status != 428)
        {
            return RegError("PKG0002", "device flow poll failed (HTTP " + std::to_string(k_Poll->m_Status) +
                                           "): " + BodyErrorHint(*k_Poll));
        }
        const int64_t k_ClampedWait = std::clamp<int64_t>(waitS, 1, 300);
#ifdef _WIN32
        Sleep(static_cast<DWORD>(k_ClampedWait * 1000));
#else
        sleep(static_cast<unsigned>(k_ClampedWait));
#endif
    }
    return RegError("PKG0002", "device flow login timed out");
}

} // namespace Agni::Project
