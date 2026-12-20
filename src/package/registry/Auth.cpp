#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
// clang-format on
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
#include "registry_source.hpp"

#include "diagnostic_render.hpp"
#include "protocol/Json.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <iostream>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::project {
namespace {

using registry_internal::body_error_hint;
using registry_internal::http_request;
using registry_internal::json_text_view;
using registry_internal::reg_error;
using registry_internal::shown;
using registry_internal::url_decode;
using registry_internal::url_encode;
using registry_internal::valid_bearer_token_syntax;

// ---------- Crypto/Random + Base64URL + Browser PKCE Helpers ----------

std::vector<uint8_t> random_bytes(size_t n) {
    std::vector<uint8_t> buf(n, 0);
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) {
        return buf;
    }
#endif
    std::random_device rd;
    for (uint8_t& b : buf) {
        b = static_cast<uint8_t>(rd() & 0xFFU);
    }
    return buf;
}

std::string base64url_nopad(const std::vector<uint8_t>& bytes) {
    static constexpr char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t b0 = bytes[i];
        const uint32_t b1 = (i + 1 < bytes.size()) ? bytes[i + 1] : 0U;
        const uint32_t b2 = (i + 2 < bytes.size()) ? bytes[i + 2] : 0U;
        const uint32_t v = (b0 << 16U) | (b1 << 8U) | b2;
        out.push_back(tbl[(v >> 18U) & 0x3FU]);
        out.push_back(tbl[(v >> 12U) & 0x3FU]);
        if (i + 1 < bytes.size()) {
            out.push_back(tbl[(v >> 6U) & 0x3FU]);
        }
        if (i + 2 < bytes.size()) {
            out.push_back(tbl[v & 0x3FU]);
        }
    }
    return out;
}

std::vector<uint8_t> hex_decode_bytes(std::string_view hex) {
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    const auto nibble = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') {
            return static_cast<uint8_t>(c - '0');
        }
        return static_cast<uint8_t>(10 + (c - 'a'));
    };
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<uint8_t>((nibble(hex[i]) << 4U) | nibble(hex[i + 1])));
    }
    return out;
}

void open_browser_url(const std::string& url) {
#ifdef _WIN32
    auto read_wenv = [](const wchar_t* name) -> std::optional<std::wstring> {
        const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
        if (need == 0) {
            return std::nullopt;
        }
        std::wstring buf(need, L'\0');
        const DWORD got = GetEnvironmentVariableW(name, buf.data(), need);
        if (got == 0 || got >= need) {
            return std::nullopt;
        }
        buf.resize(got);
        return buf;
    };
    const auto saved_agni = read_wenv(L"AGNI_REGISTRY_TOKEN");
    const auto saved_crux = read_wenv(L"CRUX_REGISTRY_TOKEN");
    SetEnvironmentVariableW(L"AGNI_REGISTRY_TOKEN", nullptr);
    SetEnvironmentVariableW(L"CRUX_REGISTRY_TOKEN", nullptr);
    const int wlen =
        MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), nullptr, 0);
    if (wlen > 0) {
        std::wstring wurl(static_cast<size_t>(wlen), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), wurl.data(),
                            wlen);
        ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (saved_agni) {
        SetEnvironmentVariableW(L"AGNI_REGISTRY_TOKEN", saved_agni->c_str());
    }
    if (saved_crux) {
        SetEnvironmentVariableW(L"CRUX_REGISTRY_TOKEN", saved_crux->c_str());
    }
#else
#if defined(__APPLE__)
    constexpr const char* opener = "open";
#else
    constexpr const char* opener = "xdg-open";
#endif
    const pid_t pid = fork();
    if (pid == 0) {
        const pid_t grand = fork();
        if (grand == 0) {
            ::unsetenv("AGNI_REGISTRY_TOKEN");
            ::unsetenv("CRUX_REGISTRY_TOKEN");
            execlp(opener, opener, url.c_str(), nullptr);
            _exit(127);
        }
        _exit(grand < 0 ? 1 : 0);
    }
    if (pid > 0) {
        int status = 0;
        (void)::waitpid(pid, &status, 0);
    }
#endif
}

} // namespace

std::expected<std::string, Error> try_registry_whoami(const RegistryConfig& cfg,
                                                       const std::string& token) {
    if (!valid_bearer_token_syntax(token)) {
        return reg_error("PKG0001", "registry token must be printable ASCII without whitespace");
    }
    const auto resp =
        http_request("GET", cfg.api_url + "/whoami", {{"Authorization", "Bearer " + token}},
                     nullptr, size_t{64} * 1024);
    if (!resp) return std::unexpected(resp.error());
    if (resp->status == 401 || resp->status == 403) {
        return reg_error("PKG0002", "registry token rejected (" + std::to_string(resp->status) +
                                        "): " + body_error_hint(*resp));
    }
    if (resp->status != 200) {
        return reg_error("PKG0002", "failed to verify token at " + cfg.api_url + "/whoami (HTTP " +
                                        std::to_string(resp->status) +
                                        "): " + body_error_hint(*resp));
    }
    auto parsed = Agni::Protocol::TryParseJson(json_text_view(resp->body));
    if (!parsed.m_Value) {
        return reg_error("PKG0002",
                         std::string("malformed JSON from registry owners: ") + parsed.m_Error);
    }
    const auto& j = *parsed.m_Value;
    if (const auto* login = j.StringAt("github_login"); login && !login->empty()) {
        return *login;
    }
    return std::string("authenticated-user");
}

// Wave R6: remove once cli/lsp switch to Try*
std::string registry_whoami(const RegistryConfig& cfg, const std::string& token) {
    auto result = try_registry_whoami(cfg, token);
    if (!result) throw result.error();
    return std::move(*result);
}

std::expected<std::string, Error> try_registry_login_browser(const RegistryConfig& cfg) {
    const auto verifier = base64url_nopad(random_bytes(32));
    const auto sha_hex = crux::sha256_hex(verifier);
    const auto challenge = base64url_nopad(hex_decode_bytes(sha_hex));
    const auto state = base64url_nopad(random_bytes(24));

#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return reg_error("PKG0002", "cannot initialize Winsock for browser login callback");
    }
    struct WsaGuard {
        ~WsaGuard() {
            WSACleanup();
        }
    } wsa_guard;
    SOCKET srv = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        return reg_error("PKG0002", "cannot open loopback socket for browser login");
    }
    struct SockGuard {
        SOCKET s;
        ~SockGuard() {
            if (s != INVALID_SOCKET) {
                closesocket(s);
            }
        }
    } srv_guard{srv};
#else
    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        return reg_error("PKG0002", "cannot open loopback socket for browser login");
    }
    struct SockGuard {
        int s;
        ~SockGuard() {
            if (s >= 0) {
                ::close(s);
            }
        }
    } srv_guard{srv};
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(srv, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(srv, 1) != 0) {
        return reg_error("PKG0002", "cannot bind loopback listener for browser login");
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        return reg_error("PKG0002", "cannot query loopback port");
    }
    const uint16_t port = ntohs(addr.sin_port);

    const std::string origin = cfg.api_url.ends_with("/api/v1")
                                   ? cfg.api_url.substr(0, cfg.api_url.size() - 7)
                                   : cfg.canonical_url;
    const std::string login_url = origin + "/auth/github/start?port=" + std::to_string(port) +
                                  "&code_challenge=" + url_encode(challenge) +
                                  "&state=" + url_encode(state);
    std::cerr << "Open this URL to log in:\n  " << shown(login_url) << "\n";
    open_browser_url(login_url);

    // Wait up to 3 minutes for the loopback callback.
#ifdef _WIN32
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(srv, &fds);
    timeval tv{180, 0};
    if (::select(0, &fds, nullptr, nullptr, &tv) <= 0) {
        return reg_error("PKG0002", "browser login timed out waiting for OAuth callback");
    }
    SOCKET cli = ::accept(srv, nullptr, nullptr);
    SockGuard cli_guard{cli};
    if (cli == INVALID_SOCKET) {
        return reg_error("PKG0002", "failed to accept loopback login callback");
    }
#else
    pollfd pfd{srv, POLLIN, 0};
    if (::poll(&pfd, 1, 180 * 1000) <= 0) {
        return reg_error("PKG0002", "browser login timed out waiting for OAuth callback");
    }
    int cli = ::accept(srv, nullptr, nullptr);
    SockGuard cli_guard{cli};
    if (cli < 0) {
        return reg_error("PKG0002", "failed to accept loopback login callback");
    }
#endif
    std::array<char, 8192> req_buf{};
#ifdef _WIN32
    const int n = ::recv(cli, req_buf.data(), static_cast<int>(req_buf.size() - 1), 0);
#else
    const ssize_t n = ::recv(cli, req_buf.data(), req_buf.size() - 1, 0);
#endif
    const std::string req_str(n > 0 ? req_buf.data() : "", n > 0 ? static_cast<size_t>(n) : 0);

    std::string code, cb_state;
    bool valid_cb = false;
    const auto line_end = req_str.find("\r\n");
    const std::string_view req_line = line_end == std::string_view::npos
                                          ? std::string_view(req_str).substr(0, req_str.find('\n'))
                                          : std::string_view(req_str).substr(0, line_end);
    if (req_line.starts_with("GET ")) {
        const auto sp2 = req_line.find(' ', 4);
        const std::string_view target =
            sp2 == std::string_view::npos ? req_line.substr(4) : req_line.substr(4, sp2 - 4);
        const auto qm = target.find('?');
        const std::string_view path = qm == std::string_view::npos ? target : target.substr(0, qm);
        if (path == "/callback" && qm != std::string_view::npos) {
            const std::string_view qs = target.substr(qm + 1);
            for (size_t pos = 0; pos <= qs.size();) {
                const auto amp = qs.find('&', pos);
                const auto part = qs.substr(pos, amp == std::string_view::npos ? amp : amp - pos);
                const auto eq = part.find('=');
                if (eq != std::string_view::npos) {
                    const auto k = url_decode(part.substr(0, eq));
                    const auto v = url_decode(part.substr(eq + 1));
                    if (k == "code") {
                        code = v;
                    } else if (k == "state") {
                        cb_state = v;
                    }
                }
                if (amp == std::string_view::npos) {
                    break;
                }
                pos = amp + 1;
            }
            valid_cb = !code.empty() && cb_state == state;
        }
    }
    if (!valid_cb) {
        const std::string bad_html = "HTTP/1.1 400 Bad Request\r\nContent-Type: text/html; "
                                     "charset=utf-8\r\nConnection: close\r\n\r\n"
                                     "<html><body><h1>Agni login failed</h1><p>Invalid or "
                                     "mismatched OAuth callback.</p></body></html>";
#ifdef _WIN32
        ::send(cli, bad_html.data(), static_cast<int>(bad_html.size()), 0);
#else
        ::send(cli, bad_html.data(), bad_html.size(), 0);
#endif
        return reg_error("PKG0002", "browser login callback failed state verification or lacked code");
    }

    const std::string ok_html =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n"
        "<html><body><h1>Agni login complete</h1><p>You can close this tab.</p></body></html>";
#ifdef _WIN32
    ::send(cli, ok_html.data(), static_cast<int>(ok_html.size()), 0);
#else
    ::send(cli, ok_html.data(), ok_html.size(), 0);
#endif

    auto body = Agni::Protocol::Json::Object();
    body.Set("code", Agni::Protocol::Json::String(code));
    body.Set("code_verifier", Agni::Protocol::Json::String(verifier));
    body.Set("loopback_port", Agni::Protocol::Json::Number(port));
    body.Set("token_name", Agni::Protocol::Json::String("agni-cli"));
    auto scopes = Agni::Protocol::Json::Array();
    scopes.Push(Agni::Protocol::Json::String("publish"));
    scopes.Push(Agni::Protocol::Json::String("yank"));
    scopes.Push(Agni::Protocol::Json::String("owner"));
    body.Set("scopes", std::move(scopes));
    const std::string body_s = body.Dump();
    const std::vector<uint8_t> body_bytes(body_s.begin(), body_s.end());

    const auto ex =
        http_request("POST", cfg.api_url + "/auth/exchange", {{"Content-Type", "application/json"}},
                     &body_bytes, size_t{64} * 1024);
    if (!ex) return std::unexpected(ex.error());
    if (ex->status != 200) {
        return reg_error("PKG0002", "PKCE exchange failed (HTTP " + std::to_string(ex->status) +
                                        "): " + body_error_hint(*ex));
    }
    auto parsed_outcome = Agni::Protocol::TryParseJson(json_text_view(ex->body));
    if (!parsed_outcome.m_Value) {
        return reg_error("PKG0002", std::string("malformed JSON from registry exchange: ") +
                                        parsed_outcome.m_Error);
    }
    const auto& parsed = *parsed_outcome.m_Value;
    const auto* tok = parsed.StringAt("token");
    if (!tok || tok->empty()) {
        return reg_error("PKG0002", "registry exchange response did not contain token");
    }
    if (auto saved = try_save_registry_token(cfg, *tok); !saved) {
        return std::unexpected(saved.error());
    }
    if (const auto* login = parsed.StringAt("github_login"); login && !login->empty()) {
        return *login;
    }
    return try_registry_whoami(cfg, *tok);
}

// Wave R6: remove once cli/lsp switch to Try*
std::string registry_login_browser(const RegistryConfig& cfg) {
    auto result = try_registry_login_browser(cfg);
    if (!result) throw result.error();
    return std::move(*result);
}

std::expected<std::string, Error> try_registry_login_device(const RegistryConfig& cfg) {
    const std::vector<uint8_t> empty_json{'{', '}'};
    const auto start =
        http_request("POST", cfg.api_url + "/auth/device/start",
                     {{"Content-Type", "application/json"}}, &empty_json, size_t{64} * 1024);
    if (!start) return std::unexpected(start.error());
    if (start->status != 200) {
        return reg_error("PKG0002", "device login start failed (HTTP " +
                                        std::to_string(start->status) +
                                        "): " + body_error_hint(*start));
    }
    auto sj_outcome = Agni::Protocol::TryParseJson(json_text_view(start->body));
    if (!sj_outcome.m_Value) {
        return reg_error("PKG0002",
                         std::string("malformed JSON from registry device flow start: ") +
                             sj_outcome.m_Error);
    }
    const auto& sj = *sj_outcome.m_Value;
    const auto* dev_code = sj.StringAt("device_code");
    const auto* user_code = sj.StringAt("user_code");
    const auto* verify_uri = sj.StringAt("verification_uri");
    if (!dev_code || !user_code || !verify_uri) {
        return reg_error("PKG0002", "malformed device flow start response from registry");
    }
    const int64_t interval_s = std::max<int64_t>(1, sj.IntegerAt("interval").value_or(5));
    std::cerr << "Visit " << shown(*verify_uri) << " and enter code: " << shown(*user_code) << "\n";

    for (int attempt = 0; attempt < 60; ++attempt) {
        auto pj = Agni::Protocol::Json::Object();
        pj.Set("device_code", Agni::Protocol::Json::String(*dev_code));
        pj.Set("token_name", Agni::Protocol::Json::String("agni-cli"));
        const std::string p_str = pj.Dump();
        const std::vector<uint8_t> p_bytes(p_str.begin(), p_str.end());

        const auto poll =
            http_request("POST", cfg.api_url + "/auth/device/poll",
                         {{"Content-Type", "application/json"}}, &p_bytes, size_t{64} * 1024);
        if (!poll) return std::unexpected(poll.error());
        if (poll->status == 200) {
            auto res_outcome = Agni::Protocol::TryParseJson(json_text_view(poll->body));
            if (!res_outcome.m_Value) {
                return reg_error("PKG0002",
                                 std::string("malformed JSON from registry device flow poll: ") +
                                     res_outcome.m_Error);
            }
            const auto& res = *res_outcome.m_Value;
            if (const auto* tok = res.StringAt("token"); tok && !tok->empty()) {
                if (auto saved = try_save_registry_token(cfg, *tok); !saved) {
                    return std::unexpected(saved.error());
                }
                if (const auto* login = res.StringAt("github_login"); login && !login->empty()) {
                    return *login;
                }
                return try_registry_whoami(cfg, *tok);
            }
            const auto* status = res.StringAt("status");
            if (!status || (*status != "pending" && *status != "authorization_pending")) {
                return reg_error("PKG0002", "device flow poll failed: " + body_error_hint(*poll));
            }
        } else if (poll->status != 202 && poll->status != 400 && poll->status != 428) {
            return reg_error("PKG0002", "device flow poll failed (HTTP " +
                                            std::to_string(poll->status) +
                                            "): " + body_error_hint(*poll));
        }
#ifdef _WIN32
        Sleep(static_cast<DWORD>(interval_s * 1000));
#else
        sleep(static_cast<unsigned>(interval_s));
#endif
    }
    return reg_error("PKG0002", "device flow login timed out");
}

// Wave R6: remove once cli/lsp switch to Try*
std::string registry_login_device(const RegistryConfig& cfg) {
    auto result = try_registry_login_device(cfg);
    if (!result) throw result.error();
    return std::move(*result);
}

} // namespace crux::project
