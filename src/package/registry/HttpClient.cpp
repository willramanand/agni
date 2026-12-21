#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// clang-format off
#include <windows.h>
#include <aclapi.h>
// clang-format on
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "package/registry/HttpClient.hpp"

#include "diagnostic_render.hpp"
#include "package/Error.hpp"
#include "package/registry/Common.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni::project::registry_internal {
namespace fs = std::filesystem;
namespace {

constexpr unsigned http_timeout_ms = 120 * 1000;

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

} // namespace

std::optional<fs::path> abs_env_path(const char* name) {
    const auto v = TryEnvironmentValue(name);
    if (!v || !*v || (*v)->empty()) {
        return std::nullopt;
    }
    fs::path p(**v);
    return p.is_absolute() ? std::optional<fs::path>(p) : std::nullopt;
}

std::optional<fs::path> abs_agni_env_path(const char* suffix) {
    const auto v = TryAgniEnv(suffix);
    if (!v || !*v || (*v)->empty()) {
        return std::nullopt;
    }
    fs::path p(**v);
    return p.is_absolute() ? std::optional<fs::path>(p) : std::nullopt;
}

std::string trim_copy(std::string_view sv) {
    size_t b = 0;
    while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) {
        ++b;
    }
    size_t e = sv.size();
    while (e > b &&
           (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) {
        --e;
    }
    return std::string(sv.substr(b, e - b));
}

std::string registry_dir_id(std::string_view canonical_url) {
    return Agni::sha256_hex(canonical_url).substr(0, 24);
}

std::string json_text_view(const std::vector<uint8_t>& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

bool allow_insecure_registry() {
    if (const auto v = TryAgniEnv("ALLOW_INSECURE_REGISTRY"); v && *v) {
        return **v == "1" || ascii_lower(**v) == "true";
    }
    return false;
}

bool is_loopback_http(std::string_view rest) {
    const auto slash = rest.find('/');
    const std::string_view authority =
        slash == std::string_view::npos ? rest : rest.substr(0, slash);
    if (authority.empty()) {
        return false;
    }
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) {
            return false;
        }
        const std::string host = ascii_lower(authority.substr(0, close + 1));
        const std::string_view tail = authority.substr(close + 1);
        if (host != "[::1]") {
            return false;
        }
        if (tail.empty()) {
            return true;
        }
        if (tail.front() != ':' || tail.size() == 1) {
            return false;
        }
        return std::all_of(tail.begin() + 1, tail.end(),
                           [](char c) { return c >= '0' && c <= '9'; });
    }
    const auto colon = authority.rfind(':');
    const std::string host =
        ascii_lower(colon == std::string_view::npos ? authority : authority.substr(0, colon));
    if (host != "127.0.0.1" && host != "localhost") {
        return false;
    }
    if (colon == std::string_view::npos) {
        return true;
    }
    const std::string_view port = authority.substr(colon + 1);
    return !port.empty() &&
           std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::expected<TempDirGuard, Error> TempDirGuard::create(const fs::path& parent,
                                                       std::string_view tag) {
    std::error_code ec;
    fs::create_directories(parent, ec);
    std::random_device rd;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto nonce = (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
        fs::path cand = parent / (std::string(tag) + "-" + std::to_string(nonce));
        if (fs::create_directory(cand, ec) && !ec) {
            TempDirGuard guard;
            guard.dir = std::move(cand);
            return guard;
        }
    }
    return reg_error("PKG0002", "cannot allocate temporary directory under " + parent.string());
}

TempDirGuard::~TempDirGuard() {
    if (!dir.empty()) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        if (ec) {
            std::fputs("warning: failed to remove temporary registry directory\n", stderr);
        }
    }
}

TempDirGuard& TempDirGuard::operator=(TempDirGuard&& other) noexcept {
    if (this != &other) {
        if (!dir.empty()) {
            std::error_code ec;
            fs::remove_all(dir, ec);
            if (ec) {
                std::fputs("warning: failed to remove temporary registry directory\n", stderr);
            }
        }
        dir = std::move(other.dir);
        other.dir.clear();
    }
    return *this;
}

std::expected<void, Error> atomic_write_text(const fs::path& target, std::string_view content,
                                             bool owner_only) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (ec) {
        return reg_error("PKG0003", "cannot create directory for " + target.string());
    }
    std::random_device rd;
    const auto nonce = (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
    fs::path tmp = target;
    tmp += ".tmp-" + std::to_string(nonce);
    {
#ifndef _WIN32
        const mode_t mode = owner_only ? 0600 : 0644;
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, mode);
        if (fd < 0) {
            return reg_error("PKG0003", "cannot stage file " + tmp.string());
        }
        size_t written = 0;
        while (written < content.size()) {
            const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
            if (n <= 0) {
                ::close(fd);
                fs::remove(tmp, ec);
                return reg_error("PKG0003", "cannot write file " + tmp.string());
            }
            written += static_cast<size_t>(n);
        }
        if (owner_only && ::fchmod(fd, 0600) != 0) {
            ::close(fd);
            fs::remove(tmp, ec);
            return reg_error("PKG0003", "cannot restrict permissions on " + tmp.string());
        }
        if (::close(fd) != 0) {
            fs::remove(tmp, ec);
            return reg_error("PKG0003", "cannot finalize file " + tmp.string());
        }
#else
        if (owner_only) {
            HANDLE token_handle = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token_handle)) {
                return reg_error("PKG0003", "cannot query process token for credentials ACL");
            }
            DWORD needed = 0;
            GetTokenInformation(token_handle, TokenUser, nullptr, 0, &needed);
            std::vector<uint8_t> tok_buf(needed);
            if (needed == 0 ||
                !GetTokenInformation(token_handle, TokenUser, tok_buf.data(), needed, &needed)) {
                CloseHandle(token_handle);
                return reg_error("PKG0003", "cannot query user SID for credentials ACL");
            }
            const auto* user = reinterpret_cast<const TOKEN_USER*>(tok_buf.data());
            EXPLICIT_ACCESSW ea{};
            ea.grfAccessPermissions = FILE_ALL_ACCESS;
            ea.grfAccessMode = SET_ACCESS;
            ea.grfInheritance = NO_INHERITANCE;
            ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
            ea.Trustee.ptstrName = static_cast<LPWSTR>(user->User.Sid);
            PACL new_dacl = nullptr;
            if (SetEntriesInAclW(1, &ea, nullptr, &new_dacl) != ERROR_SUCCESS || !new_dacl) {
                CloseHandle(token_handle);
                return reg_error("PKG0003", "cannot build owner-only DACL for credentials file");
            }
            SECURITY_DESCRIPTOR sd{};
            if (!InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) ||
                !SetSecurityDescriptorDacl(&sd, TRUE, new_dacl, FALSE) ||
                !SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) {
                LocalFree(new_dacl);
                CloseHandle(token_handle);
                return reg_error("PKG0003", "cannot initialize owner-only security descriptor");
            }
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.lpSecurityDescriptor = &sd;
            sa.bInheritHandle = FALSE;
            HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            LocalFree(new_dacl);
            CloseHandle(token_handle);
            if (h == INVALID_HANDLE_VALUE) {
                return reg_error("PKG0003",
                                 "cannot create owner-only credentials file " + tmp.string());
            }
            size_t written = 0;
            while (written < content.size()) {
                const DWORD chunk = static_cast<DWORD>(
                    std::min<size_t>(content.size() - written, size_t{64} * 1024));
                DWORD n = 0;
                if (!WriteFile(h, content.data() + written, chunk, &n, nullptr) || n == 0) {
                    CloseHandle(h);
                    fs::remove(tmp, ec);
                    return reg_error("PKG0003", "cannot write credentials file " + tmp.string());
                }
                written += static_cast<size_t>(n);
            }
            const bool flushed = FlushFileBuffers(h) != FALSE;
            const bool closed = CloseHandle(h) != FALSE;
            if (!flushed || !closed) {
                fs::remove(tmp, ec);
                return reg_error("PKG0003", "cannot flush credentials file " + tmp.string());
            }
        } else {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                return reg_error("PKG0003", "cannot stage file " + tmp.string());
            }
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
            out.flush();
            if (!out) {
                out.close();
                fs::remove(tmp, ec);
                return reg_error("PKG0003", "cannot write file " + tmp.string());
            }
            out.close();
        }
#endif
    }
    if (auto published = Agni::TryPublishFile(tmp, target); !published) {
        fs::remove(tmp, ec);
        return reg_error("PKG0003", published.error());
    }
    return {};
}

std::expected<void, Error> check_credentials_permissions(const fs::path& cred_path) {
#ifndef _WIN32
    struct stat st{};
    if (::lstat(cred_path.c_str(), &st) == 0) {
        if (!S_ISREG(st.st_mode)) {
            return reg_error("PKG0003", "credentials file " + cred_path.string() +
                                            " must be a regular file (not a symlink)");
        }
        if (st.st_uid != ::getuid()) {
            return reg_error("PKG0003", "credentials file " + cred_path.string() +
                                            " is not owned by the current user");
        }
        if ((st.st_mode & 0077) != 0) {
            return reg_error("PKG0003", "credentials file " + cred_path.string() +
                                            " is accessible by group/others; fix with `chmod 600`");
        }
    }
#else
    (void)cred_path;
#endif
    return {};
}

std::expected<std::string, Error> find_curl_program() {
    if (const auto chosen = abs_agni_env_path("CURL")) {
        return chosen->string();
    }
#ifdef _WIN32
    constexpr char sep = ';';
    constexpr const char* name = "curl.exe";
#else
    constexpr char sep = ':';
    constexpr const char* name = "curl";
#endif
    const auto path_val = TryEnvironmentValue("PATH");
    if (!path_val) {
        return reg_error("PKG0002", path_val.error());
    }
    const auto path_env = path_val->value_or(std::string{});
    for (size_t start = 0; start <= path_env.size();) {
        auto end = path_env.find(sep, start);
        if (end == std::string::npos) {
            end = path_env.size();
        }
        const auto dir = path_env.substr(start, end - start);
        start = end + 1;
        if (dir.empty()) {
            continue;
        }
        std::error_code ec;
        const auto cand = fs::path(dir) / name;
        if (cand.is_absolute() && fs::is_regular_file(cand, ec)) {
            return cand.string();
        }
    }
#ifdef _WIN32
    if (const auto sys = abs_env_path("SystemRoot")) {
        std::error_code ec;
        const auto sys_curl = *sys / "System32" / "curl.exe";
        if (fs::is_regular_file(sys_curl, ec)) {
            return sys_curl.string();
        }
    }
#endif
    return reg_error("PKG0002",
                     "registry operations require `curl` on PATH (or an absolute AGNI_CURL)");
}

std::expected<std::string, Error> escape_curl_cfg(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 4);
    out.push_back('"');
    for (char c : value) {
        const auto b = static_cast<unsigned char>(c);
        if (b < 0x20 || b == 0x7f) {
            return reg_error("PKG0001",
                             "registry request value contains illegal control characters");
        }
        if (c == '\\' || c == '"') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

std::expected<HttpResponse, Error> http_request(
    const std::string& method, const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::vector<uint8_t>* req_body, size_t max_download) {
    if (!valid_registry_url(url)) {
        return reg_error("PKG0001", "invalid registry request URL: " + shown(url));
    }
    const auto curl_exe = find_curl_program();
    if (!curl_exe) return std::unexpected(curl_exe.error());
    const auto cache_root = try_registry_cache_root();
    if (!cache_root) return std::unexpected(cache_root.error());
    auto scratch = TempDirGuard::create(*cache_root / "tmp", "http");
    if (!scratch) return std::unexpected(scratch.error());
    const fs::path hdr_path = scratch->dir / "headers.txt";
    const fs::path out_path = scratch->dir / "body.bin";
    const fs::path req_path = scratch->dir / "req.bin";

    const auto esc_url = escape_curl_cfg(url);
    if (!esc_url) return std::unexpected(esc_url.error());
    const auto esc_method = escape_curl_cfg(method);
    if (!esc_method) return std::unexpected(esc_method.error());
    const auto esc_hdr = escape_curl_cfg(hdr_path.string());
    if (!esc_hdr) return std::unexpected(esc_hdr.error());
    const auto esc_out = escape_curl_cfg(out_path.string());
    if (!esc_out) return std::unexpected(esc_out.error());

    std::string cfg;
    cfg += "url = " + *esc_url + "\n";
    cfg += "request = " + *esc_method + "\n";
    cfg += "silent\nshow-error\n";
    cfg += "connect-timeout = 15\n";
    cfg += "max-time = 120\n";
    cfg += "max-redirs = 3\n";
    if (url.starts_with("http://") && allow_insecure_registry()) {
        cfg += "proto = \"=http,https\"\n";
        cfg += "proto-redir = \"=http,https\"\n";
    } else {
        cfg += "proto = \"=https\"\n";
        cfg += "proto-redir = \"=https\"\n";
    }
    cfg += "max-filesize = " + std::to_string(max_download) + "\n";
    cfg += "dump-header = " + *esc_hdr + "\n";
    cfg += "output = " + *esc_out + "\n";
    cfg += "write-out = \"%{http_code}\"\n";
    for (const auto& [k, v] : headers) {
        std::string hdr_line = k;
        hdr_line += ": ";
        hdr_line += v;
        const auto esc_line = escape_curl_cfg(hdr_line);
        if (!esc_line) return std::unexpected(esc_line.error());
        cfg += "header = ";
        cfg += *esc_line;
        cfg += '\n';
    }
    if (req_body != nullptr) {
        std::ofstream req_out(req_path, std::ios::binary | std::ios::trunc);
        if (!req_out) {
            return reg_error("PKG0002", "cannot stage HTTP request payload");
        }
        if (!req_body->empty()) {
            req_out.write(reinterpret_cast<const char*>(req_body->data()),
                          static_cast<std::streamsize>(req_body->size()));
        }
        req_out.close();
        const auto esc_req = escape_curl_cfg("@" + req_path.string());
        if (!esc_req) return std::unexpected(esc_req.error());
        cfg += "data-binary = " + *esc_req + "\n";
    }

    static const std::vector<std::string> strip_env = {"AGNI_REGISTRY_TOKEN",
                                                       "CRUX_REGISTRY_TOKEN"};
    const auto res = TryCaptureProcess({*curl_exe, "--config", "-"}, size_t{64} * 1024, false,
                                       http_timeout_ms, &cfg, &strip_env);
    if (!res) {
        return reg_error("PKG0002", "HTTP request failed for " + shown(url) + ": " +
                                        shown(res.error()));
    }
    if (res->m_ExitCode != 0) {
        return reg_error("PKG0002", "HTTP request failed for " + shown(url) + ": " +
                                        shown(res->m_Err));
    }
    HttpResponse resp;
    const std::string code_str = trim_copy(res->m_Out);
    if (!code_str.empty()) {
        int parsed_status = 0;
        const auto [ptr, ec] =
            std::from_chars(code_str.data(), code_str.data() + code_str.size(), parsed_status);
        resp.status = (ec == std::errc{} && ptr == code_str.data() + code_str.size())
                          ? parsed_status
                          : 0;
    }
    {
        std::ifstream hf(hdr_path, std::ios::binary);
        std::string line;
        while (std::getline(hf, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.starts_with("HTTP/")) {
                resp.headers.clear();
                continue;
            }
            const auto colon = line.find(':');
            if (colon != std::string::npos) {
                resp.headers[ascii_lower(trim_copy(std::string_view(line).substr(0, colon)))] =
                    trim_copy(std::string_view(line).substr(colon + 1));
            }
        }
    }
    {
        std::error_code ec;
        if (fs::is_regular_file(out_path, ec)) {
            const auto sz = fs::file_size(out_path, ec);
            if (ec || sz > max_download) {
                return reg_error("PKG0007", "registry response exceeds size limit for " + shown(url));
            }
            resp.body.resize(static_cast<size_t>(sz));
            std::ifstream bf(out_path, std::ios::binary);
            if (sz > 0) {
                bf.read(reinterpret_cast<char*>(resp.body.data()),
                        static_cast<std::streamsize>(sz));
            }
        }
    }
    return resp;
}

std::string body_error_hint(const HttpResponse& resp) {
    if (resp.body.empty()) {
        return {};
    }
    const std::string text(reinterpret_cast<const char*>(resp.body.data()),
                           std::min(resp.body.size(), size_t{4096}));
    auto parsed = Agni::Protocol::TryParseJson(text);
    if (!parsed.m_Value) {
        return shown(text);
    }
    const auto& j = *parsed.m_Value;
    if (j.IsObject()) {
        if (const auto* m = j.StringAt("message"); m && !m->empty()) {
            return shown(*m);
        }
        if (const auto* e = j.StringAt("error"); e && !e->empty()) {
            return shown(*e);
        }
    }
    return shown(text);
}

std::expected<void, Error> hydrate_config_json(RegistryConfig& cfg, bool offline, bool allow_remote,
                                               bool fill_api, bool fill_index, bool fill_dl) {
    if (!fill_api && !fill_index && !fill_dl) {
        return {};
    }
    const auto cache_root = try_registry_cache_root();
    if (!cache_root) return std::unexpected(cache_root.error());
    const fs::path cache_dir = *cache_root / registry_dir_id(cfg.canonical_url);
    const fs::path cached_cfg_file = cache_dir / "config.json";
    std::string json_text;

    const auto apply_json = [&](const std::string& raw) -> std::expected<bool, Error> {
        auto parsed = Agni::Protocol::TryParseJson(raw);
        if (!parsed.m_Value || !parsed.m_Value->IsObject()) {
            return false;
        }
        const auto& j = *parsed.m_Value;
        if (fill_api) {
            if (const auto* api = j.StringAt("api"); api && !api->empty()) {
                if (!valid_registry_url(*api)) {
                    return reg_error("PKG0001", "registry config.json contains invalid api URL");
                }
                cfg.api_url = canonical_registry_url(*api);
            }
        }
        if (fill_index) {
            if (const auto* idx = j.StringAt("index"); idx && !idx->empty()) {
                if (!valid_registry_url(*idx)) {
                    return reg_error("PKG0001", "registry config.json contains invalid index URL");
                }
                cfg.index_url = canonical_registry_url(*idx);
            }
        }
        if (fill_dl) {
            if (const auto* dl = j.StringAt("dl"); dl && !dl->empty()) {
                if (!valid_registry_url(*dl)) {
                    return reg_error("PKG0001", "registry config.json contains invalid dl URL");
                }
                cfg.dl_url = canonical_registry_url(*dl);
            }
        }
        return true;
    };

    if (!offline && allow_remote) {
        const auto resp =
            http_request("GET", cfg.canonical_url + "/config.json", {}, nullptr, size_t{256} * 1024);
        if (!resp) {
            if (resp.error().code == "PKG0001") {
                return std::unexpected(resp.error());
            }
        } else if (resp->status == 200 && !resp->body.empty()) {
            json_text = json_text_view(resp->body);
            const auto applied = apply_json(json_text);
            if (!applied) return std::unexpected(applied.error());
            if (*applied) {
                if (auto wrote = atomic_write_text(cached_cfg_file, json_text, false); !wrote) {
                    if (wrote.error().code == "PKG0001") {
                        return std::unexpected(wrote.error());
                    }
                }
                return {};
            }
        }
    }
    std::error_code ec;
    if (fs::is_regular_file(cached_cfg_file, ec)) {
        std::ifstream f(cached_cfg_file, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        const auto applied = apply_json(ss.str());
        if (!applied) return std::unexpected(applied.error());
    }
    return {};
}

} // namespace Agni::project::registry_internal
