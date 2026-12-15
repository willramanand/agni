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
#include <aclapi.h>
#include <bcrypt.h>
#include <shellapi.h>
// clang-format on
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "diagnostic_render.hpp"
#include "hash.hpp"
#include "lsp_json.hpp"
#include "registry_source.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <toml.hpp>

namespace crux::project {
namespace {

constexpr std::string_view default_reg_url = "https://pkg.agnilang.org";
constexpr size_t max_registry_url_bytes = 2048;
constexpr size_t max_pax_bytes = 8192;
constexpr unsigned http_timeout_ms = 120 * 1000;

[[noreturn]] void fail(const std::string& code, const std::string& message) {
    throw Error(code, message);
}

std::string shown(std::string_view text) {
    std::string out(text.substr(0, 256));
    std::replace_if(
        out.begin(), out.end(),
        [](char c) {
            const auto b = static_cast<unsigned char>(c);
            return c != '\n' && (b < 0x20 || b == 0x7f || b > 0x7f);
        },
        '?');
    return out;
}

bool is_lower_hex64(std::string_view text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::optional<fs::path> abs_env_path(const char* name) {
    const auto v = environment_value(name);
    if (!v || v->empty()) {
        return std::nullopt;
    }
    fs::path p(*v);
    return p.is_absolute() ? std::optional<fs::path>(p) : std::nullopt;
}

std::optional<fs::path> abs_agni_env_path(const char* suffix) {
    const auto v = agni_env(suffix);
    if (!v || v->empty()) {
        return std::nullopt;
    }
    fs::path p(*v);
    return p.is_absolute() ? std::optional<fs::path>(p) : std::nullopt;
}

bool allow_insecure_registry() {
    if (const auto v = agni_env("ALLOW_INSECURE_REGISTRY")) {
        return *v == "1" || ascii_lower(*v) == "true";
    }
    return false;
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

struct TempDirGuard {
    fs::path dir;
    explicit TempDirGuard(const fs::path& parent, std::string_view tag) {
        std::error_code ec;
        fs::create_directories(parent, ec);
        std::random_device rd;
        for (int attempt = 0; attempt < 32; ++attempt) {
            const auto nonce = (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
            fs::path cand = parent / (std::string(tag) + "-" + std::to_string(nonce));
            if (fs::create_directory(cand, ec) && !ec) {
                dir = std::move(cand);
                return;
            }
        }
        fail("PKG0002", "cannot allocate temporary directory under " + parent.string());
    }
    ~TempDirGuard() {
        if (!dir.empty()) {
            try {
                std::error_code ec;
                fs::remove_all(dir, ec);
            } catch (...) {
                std::fputs("warning: failed to remove temporary registry directory\n", stderr);
            }
        }
    }
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
};

void atomic_write_text(const fs::path& target, std::string_view content, bool owner_only = false) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (ec) {
        fail("PKG0003", "cannot create directory for " + target.string());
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
            fail("PKG0003", "cannot stage file " + tmp.string());
        }
        size_t written = 0;
        while (written < content.size()) {
            const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
            if (n <= 0) {
                ::close(fd);
                fs::remove(tmp, ec);
                fail("PKG0003", "cannot write file " + tmp.string());
            }
            written += static_cast<size_t>(n);
        }
        if (owner_only && ::fchmod(fd, 0600) != 0) {
            ::close(fd);
            fs::remove(tmp, ec);
            fail("PKG0003", "cannot restrict permissions on " + tmp.string());
        }
        if (::close(fd) != 0) {
            fs::remove(tmp, ec);
            fail("PKG0003", "cannot finalize file " + tmp.string());
        }
#else
        if (owner_only) {
            HANDLE token_handle = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token_handle)) {
                fail("PKG0003", "cannot query process token for credentials ACL");
            }
            DWORD needed = 0;
            GetTokenInformation(token_handle, TokenUser, nullptr, 0, &needed);
            std::vector<uint8_t> tok_buf(needed);
            if (needed == 0 ||
                !GetTokenInformation(token_handle, TokenUser, tok_buf.data(), needed, &needed)) {
                CloseHandle(token_handle);
                fail("PKG0003", "cannot query user SID for credentials ACL");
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
                fail("PKG0003", "cannot build owner-only DACL for credentials file");
            }
            SECURITY_DESCRIPTOR sd{};
            if (!InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) ||
                !SetSecurityDescriptorDacl(&sd, TRUE, new_dacl, FALSE) ||
                !SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) {
                LocalFree(new_dacl);
                CloseHandle(token_handle);
                fail("PKG0003", "cannot initialize owner-only security descriptor");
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
                fail("PKG0003", "cannot create owner-only credentials file " + tmp.string());
            }
            size_t written = 0;
            while (written < content.size()) {
                const DWORD chunk = static_cast<DWORD>(
                    std::min<size_t>(content.size() - written, size_t{64} * 1024));
                DWORD n = 0;
                if (!WriteFile(h, content.data() + written, chunk, &n, nullptr) || n == 0) {
                    CloseHandle(h);
                    fs::remove(tmp, ec);
                    fail("PKG0003", "cannot write credentials file " + tmp.string());
                }
                written += static_cast<size_t>(n);
            }
            const bool flushed = FlushFileBuffers(h) != FALSE;
            const bool closed = CloseHandle(h) != FALSE;
            if (!flushed || !closed) {
                fs::remove(tmp, ec);
                fail("PKG0003", "cannot flush credentials file " + tmp.string());
            }
        } else {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                fail("PKG0003", "cannot stage file " + tmp.string());
            }
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
            out.flush();
            if (!out) {
                out.close();
                fs::remove(tmp, ec);
                fail("PKG0003", "cannot write file " + tmp.string());
            }
            out.close();
        }
#endif
    }
    try {
        crux::publish_file(tmp, target);
    } catch (const std::exception& err) {
        fs::remove(tmp, ec);
        fail("PKG0003", err.what());
    }
}

void check_credentials_permissions(const fs::path& cred_path) {
#ifndef _WIN32
    struct stat st{};
    if (::lstat(cred_path.c_str(), &st) == 0) {
        if (!S_ISREG(st.st_mode)) {
            fail("PKG0003", "credentials file " + cred_path.string() +
                                " must be a regular file (not a symlink)");
        }
        if (st.st_uid != ::getuid()) {
            fail("PKG0003",
                 "credentials file " + cred_path.string() + " is not owned by the current user");
        }
        if ((st.st_mode & 0077) != 0) {
            fail("PKG0003", "credentials file " + cred_path.string() +
                                " is accessible by group/others; fix with `chmod 600`");
        }
    }
#else
    (void)cred_path;
#endif
}

std::string find_curl_program() {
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
    const auto path_env = environment_value("PATH").value_or(std::string{});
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
    fail("PKG0002", "registry operations require `curl` on PATH (or an absolute AGNI_CURL)");
}

std::string escape_curl_cfg(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 4);
    out.push_back('"');
    for (char c : value) {
        const auto b = static_cast<unsigned char>(c);
        if (b < 0x20 || b == 0x7f) {
            fail("PKG0001", "registry request value contains illegal control characters");
        }
        if (c == '\\' || c == '"') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct HttpResponse {
    int status = 0;
    std::vector<uint8_t> body;
    std::map<std::string, std::string> headers;
};

HttpResponse http_request(const std::string& method, const std::string& url,
                          const std::vector<std::pair<std::string, std::string>>& headers = {},
                          const std::vector<uint8_t>* req_body = nullptr,
                          size_t max_download = max_registry_archive_bytes) {
    if (!valid_registry_url(url)) {
        fail("PKG0001", "invalid registry request URL: " + shown(url));
    }
    const std::string curl_exe = find_curl_program();
    TempDirGuard scratch(registry_cache_root() / "tmp", "http");
    const fs::path hdr_path = scratch.dir / "headers.txt";
    const fs::path out_path = scratch.dir / "body.bin";
    const fs::path req_path = scratch.dir / "req.bin";

    std::string cfg;
    cfg += "url = " + escape_curl_cfg(url) + "\n";
    cfg += "request = " + escape_curl_cfg(method) + "\n";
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
    cfg += "dump-header = " + escape_curl_cfg(hdr_path.string()) + "\n";
    cfg += "output = " + escape_curl_cfg(out_path.string()) + "\n";
    cfg += "write-out = \"%{http_code}\"\n";
    for (const auto& [k, v] : headers) {
        std::string hdr_line = k;
        hdr_line += ": ";
        hdr_line += v;
        cfg += "header = ";
        cfg += escape_curl_cfg(hdr_line);
        cfg += '\n';
    }
    if (req_body != nullptr) {
        std::ofstream req_out(req_path, std::ios::binary | std::ios::trunc);
        if (!req_out) {
            fail("PKG0002", "cannot stage HTTP request payload");
        }
        if (!req_body->empty()) {
            req_out.write(reinterpret_cast<const char*>(req_body->data()),
                          static_cast<std::streamsize>(req_body->size()));
        }
        req_out.close();
        cfg += "data-binary = " + escape_curl_cfg("@" + req_path.string()) + "\n";
    }

    static const std::vector<std::string> strip_env = {"AGNI_REGISTRY_TOKEN",
                                                       "CRUX_REGISTRY_TOKEN"};
    const auto res = capture_process({curl_exe, "--config", "-"}, size_t{64} * 1024, false,
                                     http_timeout_ms, &cfg, &strip_env);
    if (res.exit_code != 0) {
        fail("PKG0002", "HTTP request failed for " + shown(url) + ": " + shown(res.err));
    }
    HttpResponse resp;
    const std::string code_str = trim_copy(res.out);
    if (!code_str.empty()) {
        try {
            resp.status = std::stoi(code_str);
        } catch (...) {
            resp.status = 0;
        }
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
                fail("PKG0007", "registry response exceeds size limit for " + shown(url));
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
    try {
        const auto j = crux::lsp::parse_json(text);
        if (j.is_object()) {
            if (const auto* m = j.string_at("message"); m && !m->empty()) {
                return shown(*m);
            }
            if (const auto* e = j.string_at("error"); e && !e->empty()) {
                return shown(*e);
            }
        }
    } catch (const crux::lsp::JsonError&) {
        return shown(text);
    }
    return shown(text);
}

std::string registry_dir_id(std::string_view canonical_url) {
    return crux::sha256_hex(canonical_url).substr(0, 24);
}

std::string json_text_view(const std::vector<uint8_t>& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void hydrate_config_json(RegistryConfig& cfg, bool offline, bool allow_remote, bool fill_api = true,
                         bool fill_index = true, bool fill_dl = true) {
    if (!fill_api && !fill_index && !fill_dl) {
        return;
    }
    const fs::path cache_dir = registry_cache_root() / registry_dir_id(cfg.canonical_url);
    const fs::path cached_cfg_file = cache_dir / "config.json";
    std::string json_text;

    const auto apply_json = [&](const std::string& raw) -> bool {
        try {
            const auto j = crux::lsp::parse_json(raw);
            if (!j.is_object()) {
                return false;
            }
            if (fill_api) {
                if (const auto* api = j.string_at("api"); api && !api->empty()) {
                    if (!valid_registry_url(*api)) {
                        fail("PKG0001", "registry config.json contains invalid api URL");
                    }
                    cfg.api_url = canonical_registry_url(*api);
                }
            }
            if (fill_index) {
                if (const auto* idx = j.string_at("index"); idx && !idx->empty()) {
                    if (!valid_registry_url(*idx)) {
                        fail("PKG0001", "registry config.json contains invalid index URL");
                    }
                    cfg.index_url = canonical_registry_url(*idx);
                }
            }
            if (fill_dl) {
                if (const auto* dl = j.string_at("dl"); dl && !dl->empty()) {
                    if (!valid_registry_url(*dl)) {
                        fail("PKG0001", "registry config.json contains invalid dl URL");
                    }
                    cfg.dl_url = canonical_registry_url(*dl);
                }
            }
            return true;
        } catch (const Error&) {
            throw;
        } catch (...) {
            return false;
        }
    };

    if (!offline && allow_remote) {
        try {
            const auto resp = http_request("GET", cfg.canonical_url + "/config.json", {}, nullptr,
                                           size_t{256} * 1024);
            if (resp.status == 200 && !resp.body.empty()) {
                json_text = json_text_view(resp.body);
                if (apply_json(json_text)) {
                    atomic_write_text(cached_cfg_file, json_text, false);
                    return;
                }
            }
        } catch (const Error& err) {
            if (err.code == "PKG0001") {
                throw;
            }
        }
    }
    std::error_code ec;
    if (fs::is_regular_file(cached_cfg_file, ec)) {
        std::ifstream f(cached_cfg_file, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        apply_json(ss.str());
    }
}

// ---------- CRC32 + RFC 1951 Inflate + RFC 1952 Gzip ----------

uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1U) ^ ((crc & 1U) ? 0xEDB88320u : 0U);
        }
    }
    return ~crc;
}

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8U);
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

void write_le16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
}

void write_le32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
}

struct BitStream {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t byte_pos = 0;
    uint64_t bit_buf = 0;
    int bit_cnt = 0;

    void ensure(int need) {
        while (bit_cnt < need && byte_pos < size) {
            bit_buf |= static_cast<uint64_t>(data[byte_pos++]) << static_cast<unsigned>(bit_cnt);
            bit_cnt += 8;
        }
    }
    uint32_t read_bits(int n) {
        if (n == 0) {
            return 0;
        }
        ensure(n);
        if (bit_cnt < n) {
            fail("PKG0007", "truncated compressed archive stream");
        }
        const uint32_t v =
            static_cast<uint32_t>(bit_buf & ((uint64_t{1} << static_cast<unsigned>(n)) - 1U));
        bit_buf >>= static_cast<unsigned>(n);
        bit_cnt -= n;
        return v;
    }
    void align_byte() {
        const int drop = bit_cnt & 7;
        bit_buf >>= static_cast<unsigned>(drop);
        bit_cnt -= drop;
    }
    void read_bytes(uint8_t* dst, size_t n) {
        align_byte();
        while (bit_cnt >= 8 && n > 0) {
            *dst++ = static_cast<uint8_t>(bit_buf & 0xFFU);
            bit_buf >>= 8U;
            bit_cnt -= 8;
            --n;
        }
        if (byte_pos + n > size) {
            fail("PKG0007", "truncated compressed archive stream");
        }
        if (n > 0) {
            std::memcpy(dst, data + byte_pos, n);
            byte_pos += n;
        }
    }
};

struct HuffTable {
    static constexpr int max_bits = 15;
    std::array<uint16_t, max_bits + 1> counts{};
    std::vector<uint16_t> symbols;

    void build(const uint8_t* lengths, size_t num_syms) {
        counts.fill(0);
        for (size_t i = 0; i < num_syms; ++i) {
            if (lengths[i] > max_bits) {
                fail("PKG0007", "invalid Huffman code length in archive");
            }
            if (lengths[i] > 0) {
                ++counts[lengths[i]];
            }
        }
        std::array<uint16_t, max_bits + 1> offsets{};
        int left = 1;
        uint16_t total = 0;
        for (int b = 1; b <= max_bits; ++b) {
            left <<= 1;
            left -= static_cast<int>(counts[static_cast<size_t>(b)]);
            if (left < 0) {
                fail("PKG0007", "oversubscribed Huffman code table in archive");
            }
            offsets[static_cast<size_t>(b)] = total;
            total = static_cast<uint16_t>(total + counts[static_cast<size_t>(b)]);
        }
        symbols.assign(total, 0);
        for (size_t s = 0; s < num_syms; ++s) {
            const uint8_t len = lengths[s];
            if (len > 0) {
                symbols[offsets[len]++] = static_cast<uint16_t>(s);
            }
        }
    }

    uint16_t decode(BitStream& bs) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= max_bits; ++len) {
            code |= static_cast<int>(bs.read_bits(1));
            const int count = counts[static_cast<size_t>(len)];
            if (code - count < first) {
                return symbols[static_cast<size_t>(index) +
                               (static_cast<size_t>(code) - static_cast<size_t>(first))];
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        fail("PKG0007", "invalid Huffman symbol in archive");
    }
};

std::vector<uint8_t> gunzip_bounded(const std::vector<uint8_t>& gz, size_t max_out) {
    if (gz.size() < 18 || gz[0] != 0x1FU || gz[1] != 0x8BU || gz[2] != 0x08U) {
        fail("PKG0007", "archive is not a valid gzip stream");
    }
    const uint8_t flg = gz[3];
    if ((flg & 0xE0U) != 0) {
        fail("PKG0007", "gzip header uses unsupported reserved flags");
    }
    size_t pos = 10;
    if ((flg & 0x04U) != 0) { // FEXTRA
        if (pos + 2 > gz.size()) {
            fail("PKG0007", "truncated gzip header");
        }
        const uint16_t xlen = read_le16(gz.data() + pos);
        pos += 2U + xlen;
    }
    if ((flg & 0x08U) != 0) { // FNAME
        while (pos < gz.size() && gz[pos] != 0) {
            ++pos;
        }
        ++pos;
    }
    if ((flg & 0x10U) != 0) { // FCOMMENT
        while (pos < gz.size() && gz[pos] != 0) {
            ++pos;
        }
        ++pos;
    }
    if ((flg & 0x02U) != 0) { // FHCRC
        pos += 2;
    }
    if (pos + 8 > gz.size()) {
        fail("PKG0007", "truncated gzip header");
    }

    BitStream bs{gz.data(), gz.size(), pos, 0, 0};
    std::vector<uint8_t> out;

    static constexpr std::array<uint16_t, 29> len_base{3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                                       15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                                       67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr std::array<uint8_t, 29> len_extra{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                       2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr std::array<uint16_t, 30> dist_base{
        1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr std::array<uint8_t, 30> dist_extra{0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                                        4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                                        9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static constexpr std::array<uint8_t, 19> clen_order{16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                        11, 4,  12, 3, 13, 2, 14, 1, 15};

    uint32_t bfinal = 0;
    do {
        bfinal = bs.read_bits(1);
        const uint32_t btype = bs.read_bits(2);
        if (btype == 3U) {
            fail("PKG0007", "invalid deflate block type in archive");
        }
        if (btype == 0U) {
            std::array<uint8_t, 4> hdr{};
            bs.read_bytes(hdr.data(), 4);
            const uint16_t len = read_le16(hdr.data());
            const uint16_t nlen = read_le16(hdr.data() + 2);
            if (static_cast<uint16_t>(len ^ 0xFFFFU) != nlen) {
                fail("PKG0007", "corrupt uncompressed block length in archive");
            }
            if (out.size() + len > max_out) {
                fail("PKG0007", "archive uncompressed size exceeds 64 MiB limit");
            }
            const size_t old = out.size();
            out.resize(old + len);
            if (len > 0) {
                bs.read_bytes(out.data() + old, len);
            }
            continue;
        }
        HuffTable litlen_tab, dist_tab;
        if (btype == 1U) {
            std::array<uint8_t, 288> ll{};
            for (int i = 0; i <= 143; ++i) {
                ll[static_cast<size_t>(i)] = 8;
            }
            for (int i = 144; i <= 255; ++i) {
                ll[static_cast<size_t>(i)] = 9;
            }
            for (int i = 256; i <= 279; ++i) {
                ll[static_cast<size_t>(i)] = 7;
            }
            for (int i = 280; i <= 287; ++i) {
                ll[static_cast<size_t>(i)] = 8;
            }
            litlen_tab.build(ll.data(), ll.size());
            std::array<uint8_t, 32> dl{};
            dl.fill(5);
            dist_tab.build(dl.data(), dl.size());
        } else {
            const size_t hlit = bs.read_bits(5) + 257U;
            const size_t hdist = bs.read_bits(5) + 1U;
            const size_t hclen = bs.read_bits(4) + 4U;
            if (hlit > 286 || hdist > 30) {
                fail("PKG0007", "invalid dynamic Huffman header in archive");
            }
            std::array<uint8_t, 19> cl_lengths{};
            for (size_t i = 0; i < hclen; ++i) {
                cl_lengths[clen_order[i]] = static_cast<uint8_t>(bs.read_bits(3));
            }
            HuffTable cl_tab;
            cl_tab.build(cl_lengths.data(), cl_lengths.size());
            std::vector<uint8_t> lengths(hlit + hdist, 0);
            for (size_t i = 0; i < hlit + hdist;) {
                const uint16_t sym = cl_tab.decode(bs);
                if (sym < 16U) {
                    lengths[i++] = static_cast<uint8_t>(sym);
                } else {
                    size_t rep = 0;
                    uint8_t val = 0;
                    if (sym == 16U) {
                        if (i == 0) {
                            fail("PKG0007", "invalid Huffman repeat in archive");
                        }
                        val = lengths[i - 1];
                        rep = 3U + bs.read_bits(2);
                    } else if (sym == 17U) {
                        rep = 3U + bs.read_bits(3);
                    } else {
                        rep = 11U + bs.read_bits(7);
                    }
                    if (i + rep > lengths.size()) {
                        fail("PKG0007", "Huffman code length overflow in archive");
                    }
                    for (size_t r = 0; r < rep; ++r) {
                        lengths[i++] = val;
                    }
                }
            }
            litlen_tab.build(lengths.data(), hlit);
            dist_tab.build(lengths.data() + hlit, hdist);
        }
        for (;;) {
            const uint16_t sym = litlen_tab.decode(bs);
            if (sym < 256U) {
                if (out.size() + 1 > max_out) {
                    fail("PKG0007", "archive uncompressed size exceeds 64 MiB limit");
                }
                out.push_back(static_cast<uint8_t>(sym));
            } else if (sym == 256U) {
                break;
            } else {
                const size_t lidx = static_cast<size_t>(sym) - 257U;
                if (lidx >= len_base.size()) {
                    fail("PKG0007", "invalid length symbol in archive");
                }
                const size_t length = len_base[lidx] + bs.read_bits(len_extra[lidx]);
                const uint16_t dsym = dist_tab.decode(bs);
                if (dsym >= dist_base.size()) {
                    fail("PKG0007", "invalid distance symbol in archive");
                }
                const size_t dist = dist_base[dsym] + bs.read_bits(dist_extra[dsym]);
                if (dist == 0 || dist > out.size()) {
                    fail("PKG0007", "invalid back-reference distance in archive");
                }
                if (out.size() + length > max_out) {
                    fail("PKG0007", "archive uncompressed size exceeds 64 MiB limit");
                }
                for (size_t k = 0; k < length; ++k) {
                    out.push_back(out[out.size() - dist]);
                }
            }
        }
    } while (bfinal == 0U);

    std::array<uint8_t, 8> trailer{};
    bs.read_bytes(trailer.data(), 8);
    const uint32_t want_crc = read_le32(trailer.data());
    const uint32_t want_size = read_le32(trailer.data() + 4);
    const uint32_t got_crc = crc32_ieee(out.data(), out.size());
    const uint32_t got_size = static_cast<uint32_t>(out.size() & 0xFFFFFFFFULL);
    if (want_crc != got_crc || want_size != got_size) {
        fail("PKG0007", "gzip CRC32/ISIZE mismatch in archive");
    }
    if (bs.byte_pos != gz.size() || bs.bit_cnt != 0) {
        fail("PKG0007", "trailing bytes after gzip trailer in archive");
    }
    return out;
}

std::vector<uint8_t> gzip_stored_deterministic(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> gz;
    gz.reserve(raw.size() + 64 + (raw.size() / 65535 + 1) * 5);
    // Deterministic RFC 1952 header: MTIME=0, XFL=0, OS=3 (Unix).
    gz.insert(gz.end(), {0x1FU, 0x8BU, 0x08U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x03U});
    size_t pos = 0;
    do {
        const size_t rem = raw.size() - pos;
        const uint16_t chunk = static_cast<uint16_t>(std::min<size_t>(rem, 65535U));
        const uint8_t bfinal = (pos + chunk == raw.size()) ? 0x01U : 0x00U;
        gz.push_back(bfinal);
        write_le16(gz, chunk);
        write_le16(gz, static_cast<uint16_t>(~chunk));
        if (chunk > 0) {
            gz.insert(gz.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                      raw.begin() + static_cast<std::ptrdiff_t>(pos + chunk));
        }
        pos += chunk;
    } while (pos < raw.size());
    write_le32(gz, crc32_ieee(raw.data(), raw.size()));
    write_le32(gz, static_cast<uint32_t>(raw.size() & 0xFFFFFFFFULL));
    return gz;
}

// ---------- Path Security & Tar Rules (§4.2 & §5.3) ----------

bool is_windows_reserved_stem(std::string_view seg) {
    const auto dot = seg.find('.');
    const std::string stem = ascii_lower(dot == std::string_view::npos ? seg : seg.substr(0, dot));
    static const std::set<std::string_view> exact = {"con", "prn", "aux", "nul"};
    if (exact.contains(stem)) {
        return true;
    }
    if (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) &&
        stem[3] >= '1' && stem[3] <= '9') {
        return true;
    }
    return false;
}

bool valid_utf8(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        const auto b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80U) {
            ++i;
            continue;
        }
        size_t need = 0;
        uint32_t cp = 0;
        uint32_t min_cp = 0;
        if ((b0 & 0xE0U) == 0xC0U) {
            need = 2;
            cp = b0 & 0x1FU;
            min_cp = 0x80U;
        } else if ((b0 & 0xF0U) == 0xE0U) {
            need = 3;
            cp = b0 & 0x0FU;
            min_cp = 0x800U;
        } else if ((b0 & 0xF8U) == 0xF0U) {
            need = 4;
            cp = b0 & 0x07U;
            min_cp = 0x10000U;
        } else {
            return false;
        }
        if (i + need > s.size()) {
            return false;
        }
        for (size_t k = 1; k < need; ++k) {
            const auto bk = static_cast<unsigned char>(s[i + k]);
            if ((bk & 0xC0U) != 0x80U) {
                return false;
            }
            cp = (cp << 6U) | (bk & 0x3FU);
        }
        if (cp < min_cp || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
            return false;
        }
        i += need;
    }
    return true;
}

std::string validate_archive_relpath(std::string_view raw, bool is_dir) {
    if (raw.empty()) {
        fail("PKG0007", "archive contains empty entry path");
    }
    if (!valid_utf8(raw)) {
        fail("PKG0007", "archive entry path is not valid UTF-8: " + shown(raw));
    }
    if (raw.front() == '/' || raw.starts_with("./")) {
        fail("PKG0007", "archive entry path escapes root: " + shown(raw));
    }
    if (is_dir && raw.back() == '/') {
        raw.remove_suffix(1);
    }
    if (raw.empty() || raw.back() == '/') {
        fail("PKG0007", "archive contains malformed entry path: " + shown(raw));
    }
    if (raw.size() > 1024) {
        fail("PKG0007", "archive entry path exceeds 1024 bytes");
    }
    for (char c : raw) {
        const auto b = static_cast<unsigned char>(c);
        if (b < 0x20 || b == 0x7f || c == '\\' || c == ':' || c == '<' || c == '>' || c == '"' ||
            c == '|' || c == '?' || c == '*') {
            fail("PKG0007", "archive entry path contains forbidden character: " + shown(raw));
        }
    }
    std::string normalized;
    size_t seg_idx = 0;
    for (size_t start = 0; start <= raw.size();) {
        auto end = raw.find('/', start);
        if (end == std::string_view::npos) {
            end = raw.size();
        }
        const std::string_view seg = raw.substr(start, end - start);
        if (seg.empty() || seg == "." || seg == ".." || seg.back() == '.' || seg.back() == ' ') {
            fail("PKG0007", "archive entry segment is unsafe: " + shown(raw));
        }
        if (is_windows_reserved_stem(seg)) {
            fail("PKG0007", "archive entry uses Windows reserved name: " + shown(raw));
        }
        const std::string low = ascii_lower(seg);
        if (low == ".git" || low == ".agni" || low == ".crux" || low.starts_with(".env")) {
            fail("PKG0007", "archive contains forbidden metadata path: " + shown(raw));
        }
        if (seg_idx++ > 0) {
            normalized.push_back('/');
        }
        normalized.append(seg);
        if (end == raw.size()) {
            break;
        }
        start = end + 1;
    }
    return normalized;
}

uint64_t parse_tar_octal(const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == 0)) {
        ++i;
    }
    uint64_t val = 0;
    for (; i < n && p[i] != 0 && p[i] != ' '; ++i) {
        if (p[i] < '0' || p[i] > '7') {
            fail("PKG0007", "invalid octal field in tar header");
        }
        val = (val << 3U) | static_cast<uint64_t>(p[i] - '0');
    }
    return val;
}

bool all_zero_512(const uint8_t* p) {
    for (size_t i = 0; i < 512; ++i) {
        if (p[i] != 0) {
            return false;
        }
    }
    return true;
}

std::string read_tar_cstr(const uint8_t* p, size_t n) {
    size_t len = 0;
    while (len < n && p[len] != 0) {
        ++len;
    }
    return std::string(reinterpret_cast<const char*>(p), len);
}

void write_tar_octal(uint8_t* dst, size_t width, uint64_t val) {
    std::memset(dst, '0', width - 1);
    dst[width - 1] = 0;
    for (size_t i = width - 1; i > 0; --i) {
        dst[i - 1] = static_cast<uint8_t>('0' + (val & 7U));
        val >>= 3U;
    }
}

void append_tar_header(std::vector<uint8_t>& tar, std::string_view name, std::string_view prefix,
                       uint8_t typeflag, uint64_t size) {
    std::array<uint8_t, 512> hdr{};
    std::memcpy(hdr.data(), name.data(), std::min<size_t>(name.size(), 100));
    write_tar_octal(hdr.data() + 100, 8, typeflag == '5' ? 0755U : 0644U);
    write_tar_octal(hdr.data() + 108, 8, 0U);
    write_tar_octal(hdr.data() + 116, 8, 0U);
    write_tar_octal(hdr.data() + 124, 12, size);
    write_tar_octal(hdr.data() + 136, 12, 0U);
    std::memset(hdr.data() + 148, ' ', 8);
    hdr[156] = typeflag;
    std::memcpy(hdr.data() + 257, "ustar\0", 6);
    std::memcpy(hdr.data() + 263, "00", 2);
    if (!prefix.empty()) {
        std::memcpy(hdr.data() + 345, prefix.data(), std::min<size_t>(prefix.size(), 155));
    }
    uint64_t sum = 0;
    for (uint8_t b : hdr) {
        sum += b;
    }
    write_tar_octal(hdr.data() + 148, 7, sum);
    hdr[155] = ' ';
    tar.insert(tar.end(), hdr.begin(), hdr.end());
}

void parse_pax_overrides(const uint8_t* buf, size_t len, std::optional<std::string>& out_path,
                         std::optional<uint64_t>& out_size) {
    size_t pos = 0;
    while (pos < len) {
        size_t sp = pos;
        while (sp < len && buf[sp] >= '0' && buf[sp] <= '9') {
            ++sp;
        }
        if (sp == pos || sp >= len || buf[sp] != ' ') {
            fail("PKG0007", "malformed PAX extended header in archive");
        }
        uint64_t rec_len = 0;
        for (size_t k = pos; k < sp; ++k) {
            const uint64_t digit = static_cast<uint64_t>(buf[k] - '0');
            if (rec_len > (max_pax_bytes - digit) / 10) {
                fail("PKG0007", "PAX record length overflow in archive");
            }
            rec_len = rec_len * 10 + digit;
        }
        if (rec_len < static_cast<uint64_t>(sp - pos + 3) ||
            pos + rec_len > static_cast<uint64_t>(len)) {
            fail("PKG0007", "out-of-bounds PAX record length in archive");
        }
        const size_t rec_end = pos + static_cast<size_t>(rec_len);
        if (buf[rec_end - 1] != '\n') {
            fail("PKG0007", "unterminated PAX record in archive");
        }
        const std::string_view kv(reinterpret_cast<const char*>(buf + sp + 1),
                                  rec_end - (sp + 1) - 1);
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos) {
            fail("PKG0007", "malformed PAX key/value record");
        }
        const std::string_view key = kv.substr(0, eq);
        const std::string_view val = kv.substr(eq + 1);
        if (key == "path") {
            out_path = std::string(val);
        } else if (key == "size") {
            uint64_t parsed = 0;
            if (val.empty()) {
                fail("PKG0007", "empty PAX size override");
            }
            for (char c : val) {
                if (c < '0' || c > '9') {
                    fail("PKG0007", "invalid PAX size override");
                }
                const uint64_t digit = static_cast<uint64_t>(c - '0');
                if (parsed > (max_registry_single_file_bytes - digit) / 10) {
                    fail("PKG0007", "PAX size override exceeds maximum file limit");
                }
                parsed = parsed * 10 + digit;
            }
            out_size = parsed;
        }
        pos = rec_end;
    }
}

// ---------- Gitignore & Publish File Discovery ----------

bool glob_match(std::string_view pat, std::string_view str) {
    size_t p = 0, s = 0, star = std::string_view::npos, match_s = 0;
    while (s < str.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s])) {
            ++p;
            ++s;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            match_s = s;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            s = ++match_s;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') {
        ++p;
    }
    return p == pat.size();
}

struct GitignoreRule {
    bool negate = false;
    bool dir_only = false;
    bool anchored = false;
    std::string pattern;
};

std::vector<GitignoreRule> load_gitignore(const fs::path& root) {
    std::vector<GitignoreRule> rules;
    std::ifstream in(root / ".gitignore", std::ios::binary);
    if (!in) {
        return rules;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line.front() == '#') {
            continue;
        }
        GitignoreRule r;
        std::string_view sv(line);
        if (sv.front() == '!') {
            r.negate = true;
            sv.remove_prefix(1);
        }
        if (sv.empty()) {
            continue;
        }
        if (sv.back() == '/') {
            r.dir_only = true;
            sv.remove_suffix(1);
        }
        if (!sv.empty() && sv.front() == '/') {
            r.anchored = true;
            sv.remove_prefix(1);
        } else if (sv.find('/') != std::string_view::npos) {
            r.anchored = true;
        }
        if (!sv.empty()) {
            r.pattern = std::string(sv);
            rules.push_back(std::move(r));
        }
    }
    return rules;
}

bool gitignored_by(const std::vector<GitignoreRule>& rules, std::string_view rel_path,
                   std::string_view base_name, bool is_dir) {
    bool ignored = false;
    for (const auto& r : rules) {
        if (r.dir_only && !is_dir) {
            continue;
        }
        const bool hit =
            r.anchored ? glob_match(r.pattern, rel_path) : glob_match(r.pattern, base_name);
        if (hit) {
            ignored = !r.negate;
        }
    }
    return ignored;
}

bool builtin_excluded_entry(std::string_view rel_path, std::string_view base_name, bool is_dir) {
    const std::string low = ascii_lower(base_name);
    if (low == ".git" || low == ".agni" || low == ".crux" || low == ".ds_store" ||
        low.starts_with(".env") || low.ends_with(".staged") ||
        (is_dir && (low == "target" || low == "build" || low.starts_with("build-")))) {
        return true;
    }
    (void)rel_path;
    return false;
}

// ---------- Sparse Index JSON Parsing ----------

std::vector<RegistryIndexVersion> parse_sparse_ndjson(std::string_view raw,
                                                      std::string_view expected_pkg) {
    std::vector<RegistryIndexVersion> out;
    size_t pos = 0;
    while (pos <= raw.size()) {
        size_t end = raw.find('\n', pos);
        if (end == std::string_view::npos) {
            end = raw.size();
        }
        const std::string line = trim_copy(raw.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty()) {
            continue;
        }
        crux::lsp::Json obj;
        try {
            obj = crux::lsp::parse_json(line);
        } catch (...) {
            fail("PKG0007", "invalid JSON in registry sparse index for " + shown(expected_pkg));
        }
        if (!obj.is_object()) {
            fail("PKG0007", "sparse index line is not a JSON object");
        }
        RegistryIndexVersion ver;
        const auto* name = obj.string_at("name");
        const auto* vers = obj.string_at("vers");
        const auto* cksum = obj.string_at("cksum");
        const auto* tree = obj.string_at("tree_blake3");
        if (!name || !vers || !cksum || !tree || *name != expected_pkg || !parse_semver(*vers) ||
            !is_lower_hex64(*cksum) || !is_lower_hex64(*tree)) {
            fail("PKG0007", "corrupt sparse index metadata entry for " + shown(expected_pkg));
        }
        ver.name = *name;
        ver.vers = *vers;
        ver.cksum = *cksum;
        ver.tree_blake3 = *tree;
        if (const auto* yanked = obj.get("yanked"); yanked && yanked->is_boolean()) {
            ver.yanked = yanked->as_boolean();
        }
        if (const auto* deps = obj.get("deps"); deps && deps->is_array()) {
            for (const auto& d : deps->items()) {
                if (!d.is_object()) {
                    fail("PKG0007", "invalid dependency record in sparse index");
                }
                RegistryIndexDep dep;
                const auto* dn = d.string_at("name");
                const auto* dr = d.string_at("req");
                if (!dn || !dr) {
                    fail("PKG0007", "missing dependency name/req in sparse index");
                }
                dep.name = *dn;
                if (const auto* pkg = d.string_at("package"); pkg && !pkg->empty()) {
                    dep.package = *pkg;
                } else {
                    dep.package = dep.name;
                }
                dep.req = *dr;
                if (const auto* reg = d.string_at("registry"); reg && !reg->empty()) {
                    dep.registry = *reg;
                }
                if (const auto* df = d.get("default_features"); df && df->is_boolean()) {
                    dep.default_features = df->as_boolean();
                }
                if (const auto* feats = d.get("features"); feats && feats->is_array()) {
                    for (const auto& f : feats->items()) {
                        if (f.is_string()) {
                            dep.features.push_back(f.text());
                        }
                    }
                }
                ver.deps.push_back(std::move(dep));
            }
        }
        if (const auto* feats = obj.get("features"); feats && feats->is_object()) {
            for (const auto& [fk, fv] : feats->members()) {
                if (!fv.is_array()) {
                    continue;
                }
                auto& dst = ver.features[fk];
                for (const auto& item : fv.items()) {
                    if (item.is_string()) {
                        dst.push_back(item.text());
                    }
                }
            }
        }
        out.push_back(std::move(ver));
    }
    return out;
}

std::map<fs::path, RegistryOrigin>& origin_map() {
    static std::map<fs::path, RegistryOrigin> origins;
    return origins;
}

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

struct ConfiguredRegistryEntry {
    RegistryConfig cfg;
    bool has_api = false;
    bool has_index = false;
    bool has_dl = false;
};

void read_config_table(const fs::path& cfg_path, std::string& default_reg,
                       std::map<std::string, ConfiguredRegistryEntry>& named) {
    std::error_code ec;
    if (!fs::is_regular_file(cfg_path, ec)) {
        return;
    }
    std::ifstream in(cfg_path, std::ios::binary);
    if (!in) {
        return;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    toml::table tbl;
    try {
        tbl = toml::parse(ss.str(), cfg_path.string());
    } catch (const toml::parse_error& err) {
        fail("PKG0001",
             "invalid TOML in " + cfg_path.string() + ": " + std::string(err.description()));
    }
    const auto* regs = tbl["registries"].as_table();
    if (!regs) {
        return;
    }
    for (const auto& [key, node] : *regs) {
        const std::string k(key.str());
        if (k == "default") {
            if (const auto* s = node.as_string()) {
                default_reg = s->get();
            } else {
                fail("PKG0001", "[registries].default must be a string in " + cfg_path.string());
            }
            continue;
        }
        ConfiguredRegistryEntry entry;
        entry.cfg.name = k;
        if (const auto* s = node.as_string()) {
            if (!valid_registry_url(s->get())) {
                fail("PKG0001", "invalid URL for [registries." + k + "]");
            }
            entry.cfg.canonical_url = canonical_registry_url(s->get());
            entry.cfg.api_url = entry.cfg.canonical_url + "/api/v1";
            entry.cfg.index_url = entry.cfg.canonical_url + "/index";
            entry.cfg.dl_url = entry.cfg.canonical_url + "/archives";
        } else if (const auto* sub = node.as_table()) {
            const auto str_or = [&](const char* fld) -> std::string {
                if (const auto* sv = (*sub)[fld].as_string()) {
                    if (!valid_registry_url(sv->get())) {
                        fail("PKG0001",
                             "invalid " + std::string(fld) + " URL for [registries." + k + "]");
                    }
                    return canonical_registry_url(sv->get());
                }
                return {};
            };
            entry.cfg.api_url = str_or("api");
            entry.cfg.index_url = str_or("index");
            entry.cfg.dl_url = str_or("dl");
            entry.cfg.canonical_url = str_or("url");
            entry.has_api = !entry.cfg.api_url.empty();
            entry.has_index = !entry.cfg.index_url.empty();
            entry.has_dl = !entry.cfg.dl_url.empty();
            if (entry.cfg.canonical_url.empty()) {
                if (!entry.cfg.api_url.empty()) {
                    entry.cfg.canonical_url =
                        entry.cfg.api_url.ends_with("/api/v1")
                            ? entry.cfg.api_url.substr(0, entry.cfg.api_url.size() - 7)
                            : entry.cfg.api_url;
                } else if (!entry.cfg.index_url.empty()) {
                    entry.cfg.canonical_url =
                        entry.cfg.index_url.ends_with("/index")
                            ? entry.cfg.index_url.substr(0, entry.cfg.index_url.size() - 6)
                            : entry.cfg.index_url;
                } else {
                    fail("PKG0001", "[registries." + k + "] requires `url` or `api`/`index`");
                }
            }
            if (entry.cfg.api_url.empty()) {
                entry.cfg.api_url = entry.cfg.canonical_url + "/api/v1";
            }
            if (entry.cfg.index_url.empty()) {
                entry.cfg.index_url = entry.cfg.canonical_url + "/index";
            }
            if (entry.cfg.dl_url.empty()) {
                entry.cfg.dl_url = entry.cfg.canonical_url + "/archives";
            }
        } else {
            fail("PKG0001", "[registries." + k + "] must be a string or table");
        }
        named[k] = std::move(entry);
    }
}

bool valid_bearer_token_syntax(std::string_view token) {
    if (token.empty() || token.size() > 512) {
        return false;
    }
    return std::all_of(token.begin(), token.end(), [](char c) {
        const auto b = static_cast<unsigned char>(c);
        return b > 0x20 && b < 0x7f;
    });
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

std::string url_decode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return 10 + (c - 'a');
        }
        if (c >= 'A' && c <= 'F') {
            return 10 + (c - 'A');
        }
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string url_encode(std::string_view in) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() + 16);
    for (char ch : in) {
        const auto b = static_cast<unsigned char>(ch);
        if ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') ||
            b == '-' || b == '_' || b == '.' || b == '~') {
            out.push_back(static_cast<char>(b));
        } else {
            out.push_back('%');
            out.push_back(hex[(b >> 4U) & 0xFU]);
            out.push_back(hex[b & 0xFU]);
        }
    }
    return out;
}

} // namespace

std::string_view default_registry_url() {
    return default_reg_url;
}

fs::path registry_config_dir() {
    if (const auto cfg = abs_agni_env_path("CONFIG_DIR")) {
        return *cfg;
    }
    if (const auto home = abs_agni_env_path("HOME")) {
        return *home;
    }
#ifdef _WIN32
    if (const auto appdata = abs_env_path("APPDATA")) {
        return *appdata / "agni";
    }
    if (const auto local = abs_env_path("LOCALAPPDATA")) {
        return *local / "agni";
    }
#else
    if (const auto xdg = abs_env_path("XDG_CONFIG_HOME")) {
        return *xdg / "agni";
    }
    if (const auto home = abs_env_path("HOME")) {
        return *home / ".config" / "agni";
    }
#endif
    fail("PKG0002", "cannot locate registry config directory; set AGNI_CONFIG_DIR or AGNI_HOME");
}

fs::path registry_cache_root() {
    return git_cache_root().parent_path() / "registry";
}

std::string canonical_registry_url(std::string_view url) {
    std::string out(url);
    while (out.size() > 8 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

bool valid_registry_url(std::string_view url) {
    if (url.empty() || url.size() > max_registry_url_bytes) {
        return false;
    }
    for (char c : url) {
        const auto b = static_cast<unsigned char>(c);
        if (b <= 0x20 || b >= 0x7f || c == '\\' || c == '@' || c == '#' || c == '?' ||
            ((c == '[' || c == ']') && !url.starts_with("http://["))) {
            return false;
        }
    }
    if (url.starts_with("https://")) {
        const auto rest = url.substr(8);
        const auto slash = rest.find('/');
        const auto host = slash == std::string_view::npos ? rest : rest.substr(0, slash);
        return !host.empty() && host.front() != '.' && host.front() != ':';
    }
    if (url.starts_with("http://")) {
        return allow_insecure_registry() && is_loopback_http(url.substr(7));
    }
    return false;
}

bool valid_registry_package_name(std::string_view name) {
    if (name.empty() || name.size() > 64) {
        return false;
    }
    if (name.front() < 'a' || name.front() > 'z') {
        return false;
    }
    if (name.back() == '-' || name.back() == '_') {
        return false;
    }
    if (name.find("--") != std::string_view::npos || name.find("__") != std::string_view::npos) {
        return false;
    }
    for (char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    static const std::set<std::string_view> reserved = {"std",  "core", "c",   "main",
                                                        "test", "agni", "crux"};
    return !reserved.contains(name);
}

std::string canonical_package_name(std::string_view name) {
    std::string out(name);
    for (char& c : out) {
        if (c == '-') {
            c = '_';
        }
    }
    return out;
}

std::string sparse_index_relpath(std::string_view pkg_name) {
    if (!valid_registry_package_name(pkg_name)) {
        fail("PKG0001", "invalid registry package name: " + shown(pkg_name));
    }
    const std::string name(pkg_name);
    if (name.size() == 1) {
        return "index/1/" + name;
    }
    if (name.size() == 2) {
        return "index/2/" + name;
    }
    if (name.size() == 3) {
        return "index/3/" + name.substr(0, 1) + "/" + name;
    }
    return "index/" + name.substr(0, 2) + "/" + name.substr(2, 2) + "/" + name;
}

RegistryConfig resolve_registry_config(const fs::path& project_root, const std::string& name_or_url,
                                       bool offline, bool allow_remote_config) {
    std::string chosen_default(default_reg_url);
    std::map<std::string, ConfiguredRegistryEntry> named;

    read_config_table(registry_config_dir() / "config.toml", chosen_default, named);
    if (!project_root.empty()) {
        std::error_code ec;
        const fs::path agni_cfg = project_root / ".agni" / "config.toml";
        const fs::path crux_cfg = project_root / ".crux" / "config.toml";
        if (fs::is_regular_file(agni_cfg, ec)) {
            read_config_table(agni_cfg, chosen_default, named);
        } else if (fs::is_regular_file(crux_cfg, ec)) {
            read_config_table(crux_cfg, chosen_default, named);
        }
    }

    std::string key = name_or_url;
    if (key.empty()) {
        if (const auto env_url = agni_env("REGISTRY_URL"); env_url && !env_url->empty()) {
            key = *env_url;
        } else {
            key = chosen_default;
        }
    }

    if (const auto it = named.find(key); it != named.end()) {
        RegistryConfig cfg = it->second.cfg;
        hydrate_config_json(cfg, offline, allow_remote_config, !it->second.has_api,
                            !it->second.has_index, !it->second.has_dl);
        return cfg;
    }

    if (!valid_registry_url(key)) {
        fail("PKG0001", "invalid or unconfigured registry: " + shown(key));
    }
    const std::string canon_key = canonical_registry_url(key);
    for (const auto& [alias, entry] : named) {
        (void)alias;
        if (entry.cfg.canonical_url == canon_key) {
            RegistryConfig cfg = entry.cfg;
            hydrate_config_json(cfg, offline, allow_remote_config, !entry.has_api, !entry.has_index,
                                !entry.has_dl);
            return cfg;
        }
    }

    RegistryConfig cfg;
    cfg.canonical_url = canon_key;
    cfg.api_url = cfg.canonical_url + "/api/v1";
    cfg.index_url = cfg.canonical_url + "/index";
    cfg.dl_url = cfg.canonical_url + "/archives";
    hydrate_config_json(cfg, offline, allow_remote_config);
    return cfg;
}

std::optional<std::string> load_registry_token(const RegistryConfig& cfg) {
    if (const auto env_tok = agni_env("REGISTRY_TOKEN"); env_tok && !env_tok->empty()) {
        if (!valid_bearer_token_syntax(*env_tok)) {
            fail("PKG0003", "AGNI_REGISTRY_TOKEN contains invalid token characters");
        }
        return *env_tok;
    }
    const fs::path cred_path = registry_config_dir() / "credentials.toml";
    std::error_code ec;
    if (!fs::is_regular_file(cred_path, ec)) {
        return std::nullopt;
    }
    check_credentials_permissions(cred_path);
    std::ifstream in(cred_path, std::ios::binary);
    if (!in) {
        fail("PKG0003", "cannot read credentials file " + cred_path.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    toml::table tbl;
    try {
        tbl = toml::parse(ss.str(), cred_path.string());
    } catch (const toml::parse_error& err) {
        fail("PKG0003",
             "invalid TOML in " + cred_path.string() + ": " + std::string(err.description()));
    }
    const auto* regs = tbl["registries"].as_table();
    if (!regs) {
        return std::nullopt;
    }
    const auto* entry = (*regs)[cfg.canonical_url].as_table();
    if (!entry) {
        return std::nullopt;
    }
    if (const auto* tok = (*entry)["token"].as_string()) {
        if (!valid_bearer_token_syntax(tok->get())) {
            fail("PKG0003", "stored token in credentials.toml is malformed");
        }
        return tok->get();
    }
    return std::nullopt;
}

void save_registry_token(const RegistryConfig& cfg, const std::string& token) {
    if (!valid_bearer_token_syntax(token)) {
        fail("PKG0001", "registry token must be printable ASCII without whitespace");
    }
    const fs::path cred_path = registry_config_dir() / "credentials.toml";
    std::error_code ec;
    toml::table root_tbl;
    if (fs::is_regular_file(cred_path, ec)) {
        check_credentials_permissions(cred_path);
        std::ifstream in(cred_path, std::ios::binary);
        if (in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            try {
                root_tbl = toml::parse(ss.str(), cred_path.string());
            } catch (...) {
                root_tbl = toml::table{};
            }
        }
    }
    if (!root_tbl["registries"].is_table()) {
        root_tbl.insert_or_assign("registries", toml::table{});
    }
    auto* regs = root_tbl["registries"].as_table();
    regs->insert_or_assign(cfg.canonical_url, toml::table{{"token", token}});
    std::ostringstream out;
    out << root_tbl << '\n';
    atomic_write_text(cred_path, out.str(), true);
}

bool remove_registry_token(const RegistryConfig& cfg) {
    const fs::path cred_path = registry_config_dir() / "credentials.toml";
    std::error_code ec;
    if (!fs::is_regular_file(cred_path, ec)) {
        return false;
    }
    check_credentials_permissions(cred_path);
    std::ifstream in(cred_path, std::ios::binary);
    if (!in) {
        fail("PKG0003", "cannot read credentials file " + cred_path.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    in.close();
    toml::table root_tbl;
    try {
        root_tbl = toml::parse(ss.str(), cred_path.string());
    } catch (const toml::parse_error& err) {
        fail("PKG0003",
             "invalid TOML in " + cred_path.string() + ": " + std::string(err.description()));
    }
    auto* regs = root_tbl["registries"].as_table();
    if (!regs || !regs->contains(cfg.canonical_url)) {
        return false;
    }
    regs->erase(cfg.canonical_url);
    std::ostringstream out;
    out << root_tbl << '\n';
    atomic_write_text(cred_path, out.str(), true);
    return true;
}

std::vector<RegistryIndexVersion> read_cached_sparse_index(const RegistryConfig& cfg,
                                                           const std::string& pkg_name) {
    const fs::path cache_file =
        registry_cache_root() / registry_dir_id(cfg.canonical_url) / sparse_index_relpath(pkg_name);
    std::error_code ec;
    if (!fs::is_regular_file(cache_file, ec)) {
        return {};
    }
    std::ifstream f(cache_file, std::ios::binary);
    if (!f) {
        return {};
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return parse_sparse_ndjson(ss.str(), pkg_name);
}

std::vector<RegistryIndexVersion> fetch_sparse_index(const RegistryConfig& cfg,
                                                     const std::string& pkg_name, bool offline) {
    const std::string rel = sparse_index_relpath(pkg_name);
    const fs::path cache_dir = registry_cache_root() / registry_dir_id(cfg.canonical_url);
    const fs::path cache_file = cache_dir / rel;
    fs::path etag_file = cache_file;
    etag_file += ".etag";

    std::error_code ec;
    const bool has_cache = fs::is_regular_file(cache_file, ec);
    if (offline) {
        if (!has_cache) {
            fail("PKG0002",
                 "registry index for '" + pkg_name + "' is not cached and --offline was requested");
        }
        std::ifstream f(cache_file, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        return parse_sparse_ndjson(ss.str(), pkg_name);
    }

    // `cfg.index_url` already ends with `/index`; rel starts with `index/`.
    const std::string sub_rel = rel.starts_with("index/") ? rel.substr(6) : rel;
    const std::string url = cfg.index_url + "/" + sub_rel;

    const auto valid_http_hdr_val = [](std::string_view s) {
        return std::all_of(s.begin(), s.end(), [](char c) {
            const auto b = static_cast<unsigned char>(c);
            return b >= 0x20 && b != 0x7f;
        });
    };

    std::vector<std::pair<std::string, std::string>> req_headers;
    if (has_cache && fs::is_regular_file(etag_file, ec)) {
        std::ifstream ef(etag_file, std::ios::binary);
        std::string etag;
        std::getline(ef, etag);
        etag = trim_copy(etag);
        if (!etag.empty() && valid_http_hdr_val(etag)) {
            req_headers.emplace_back("If-None-Match", etag);
        }
    }

    const auto resp = http_request("GET", url, req_headers, nullptr, size_t{4} * 1024 * 1024);
    if (resp.status == 304) {
        if (!has_cache) {
            fail("PKG0002",
                 "registry returned 304 Not Modified without cached index for '" + pkg_name + "'");
        }
        std::ifstream f(cache_file, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        return parse_sparse_ndjson(ss.str(), pkg_name);
    }
    if (resp.status == 404) {
        fail("PKG0002", "package '" + pkg_name + "' not found in registry " + cfg.canonical_url);
    }
    if (resp.status != 200) {
        fail("PKG0002", "failed to fetch registry index for '" + pkg_name + "' (HTTP " +
                            std::to_string(resp.status) + "): " + body_error_hint(resp));
    }

    const std::string body_str = json_text_view(resp.body);
    auto parsed = parse_sparse_ndjson(body_str, pkg_name);
    atomic_write_text(cache_file, body_str, false);
    if (const auto eit = resp.headers.find("etag");
        eit != resp.headers.end() && !eit->second.empty() && valid_http_hdr_val(eit->second)) {
        atomic_write_text(etag_file, eit->second + "\n", false);
    } else {
        fs::remove(etag_file, ec);
    }
    return parsed;
}

void unpack_verified_tar_gz(const std::vector<uint8_t>& bytes, const fs::path& staging_dir) {
    if (bytes.size() > max_registry_archive_bytes) {
        fail("PKG0007", "downloaded registry archive exceeds 10 MiB limit");
    }
    const auto tar = gunzip_bounded(bytes, max_registry_unpacked_bytes);
    if (tar.size() % 512 != 0) {
        fail("PKG0007", "corrupt tar stream: size is not a multiple of 512 bytes");
    }

    std::error_code ec;
    fs::create_directories(staging_dir, ec);
    if (ec) {
        fail("PKG0002", "cannot create registry staging directory " + staging_dir.string());
    }

    std::set<std::string> seen_lower_paths;
    std::map<std::string, std::string> canonical_dirs;
    std::set<std::string> file_paths;
    size_t entries = 0;
    size_t total_file_bytes = 0;
    std::optional<std::string> pax_path;
    std::optional<uint64_t> pax_size;
    bool saw_eof = false;

    size_t offset = 0;
    while (offset + 512 <= tar.size()) {
        const uint8_t* hdr = tar.data() + offset;
        if (all_zero_512(hdr)) {
            for (size_t z = offset + 512; z < tar.size(); ++z) {
                if (tar[z] != 0) {
                    fail("PKG0007", "trailing non-zero data after tar EOF marker");
                }
            }
            saw_eof = true;
            break;
        }

        const uint64_t want_sum = parse_tar_octal(hdr + 148, 8);
        uint64_t got_sum = 0;
        for (size_t i = 0; i < 512; ++i) {
            got_sum += (i >= 148 && i < 156) ? static_cast<uint64_t>(' ') : hdr[i];
        }
        if (want_sum != got_sum) {
            fail("PKG0007", "tar header checksum mismatch");
        }

        const uint8_t typeflag = hdr[156];
        uint64_t size = parse_tar_octal(hdr + 124, 12);
        std::string raw_name = read_tar_cstr(hdr, 100);
        const std::string raw_prefix = read_tar_cstr(hdr + 345, 155);
        if (!raw_prefix.empty()) {
            std::string full_name = raw_prefix;
            full_name += '/';
            full_name += raw_name;
            raw_name = std::move(full_name);
        }
        offset += 512;

        if (typeflag == 'x') {
            if (size > max_pax_bytes || offset + ((size + 511) / 512) * 512 > tar.size()) {
                fail("PKG0007", "oversized or truncated PAX header in archive");
            }
            parse_pax_overrides(tar.data() + offset, static_cast<size_t>(size), pax_path, pax_size);
            offset += static_cast<size_t>(((size + 511) / 512) * 512);
            continue;
        }
        if (typeflag == 'g') {
            fail("PKG0007", "global PAX headers are forbidden in registry archives");
        }
        if (typeflag != '0' && typeflag != '\0' && typeflag != '5') {
            fail("PKG0007", "archive contains forbidden non-regular entry type");
        }
        const bool is_dir = (typeflag == '5');
        if (pax_path) {
            raw_name = *pax_path;
            pax_path.reset();
        }
        if (pax_size) {
            size = *pax_size;
            pax_size.reset();
        }

        if (++entries > max_registry_entries) {
            fail("PKG0007", "archive exceeds maximum of 4096 entries");
        }
        if (size > max_registry_single_file_bytes || (is_dir && size != 0)) {
            fail("PKG0007", "archive file exceeds 16 MiB limit or directory has non-zero size");
        }
        if (total_file_bytes + size > max_registry_unpacked_bytes) {
            fail("PKG0007", "archive total extracted bytes exceed 64 MiB limit");
        }
        const size_t padded = static_cast<size_t>(((size + 511) / 512) * 512);
        if (offset + padded > tar.size()) {
            fail("PKG0007", "truncated tar entry payload in archive");
        }

        const std::string rel = validate_archive_relpath(raw_name, is_dir);
        const std::string low_rel = ascii_lower(rel);
        if (!seen_lower_paths.insert(low_rel).second) {
            fail("PKG0007", "archive contains case-colliding path: " + shown(rel));
        }

        // Track and validate all parent directory prefixes so files never collide with dirs
        // and different case variants of an implicit/explicit parent directory cannot coexist.
        for (size_t slash = rel.find('/'); slash != std::string::npos;
             slash = rel.find('/', slash + 1)) {
            const std::string pref = rel.substr(0, slash);
            const std::string low_pref = ascii_lower(pref);
            if (file_paths.contains(low_pref)) {
                fail("PKG0007", "archive entry path traverses through regular file: " + shown(rel));
            }
            const auto [it, inserted] = canonical_dirs.emplace(low_pref, pref);
            if (!inserted && it->second != pref) {
                fail("PKG0007", "archive contains case-colliding directory: " + shown(rel));
            }
        }

        const fs::path dst = staging_dir / fs::path(rel);
        if (is_dir) {
            if (file_paths.contains(low_rel)) {
                fail("PKG0007", "archive entry collides with regular file: " + shown(rel));
            }
            const auto [it, inserted] = canonical_dirs.emplace(low_rel, rel);
            if (!inserted && it->second != rel) {
                fail("PKG0007", "archive contains case-colliding directory: " + shown(rel));
            }
            fs::create_directories(dst, ec);
            if (ec) {
                fail("PKG0002", "cannot create directory in staging cache: " + shown(rel));
            }
        } else {
            if (canonical_dirs.contains(low_rel)) {
                fail("PKG0007", "archive entry collides with directory: " + shown(rel));
            }
            file_paths.insert(low_rel);
            total_file_bytes += static_cast<size_t>(size);
            fs::create_directories(dst.parent_path(), ec);
            if (ec) {
                fail("PKG0002", "cannot create parent directory in staging cache: " + shown(rel));
            }
            std::ofstream out(dst, std::ios::binary | std::ios::trunc);
            if (!out) {
                fail("PKG0002", "cannot write extracted file: " + shown(rel));
            }
            if (size > 0) {
                out.write(reinterpret_cast<const char*>(tar.data() + offset),
                          static_cast<std::streamsize>(size));
            }
            out.close();
            if (!out) {
                fail("PKG0002", "failed writing extracted file: " + shown(rel));
            }
        }
        offset += padded;
    }
    if (!saw_eof) {
        fail("PKG0007", "truncated tar stream missing EOF marker");
    }
}

fs::path registry_checkout(const RegistryConfig& cfg, const std::string& pkg_name,
                           const std::string& version, const std::string& expected_archive_sha256,
                           const std::string& expected_tree_blake3, GitFetch fetch) {
    if (!valid_registry_package_name(pkg_name) || !parse_semver(version) ||
        !is_lower_hex64(expected_archive_sha256) ||
        (!expected_tree_blake3.empty() && !is_lower_hex64(expected_tree_blake3))) {
        fail("PKG0007", "invalid registry package selector for " + shown(pkg_name));
    }

    const fs::path reg_cache = registry_cache_root() / registry_dir_id(cfg.canonical_url) / "src";
    const std::string dir_name =
        pkg_name + "-" + version + "-" + expected_archive_sha256.substr(0, 12);
    const fs::path final_dir = reg_cache / dir_name;

    auto canon_dir = [](const fs::path& p) {
        std::error_code pec;
        fs::path c = fs::canonical(p, pec);
        if (!pec && !c.empty()) {
            return c;
        }
        c = fs::weakly_canonical(p, pec);
        return (!pec && !c.empty()) ? c : p;
    };

    std::error_code ec;
    if (fs::is_directory(final_dir, ec) && !fs::is_symlink(final_dir, ec)) {
        const std::string got_sum = tree_checksum(final_dir);
        if (!expected_tree_blake3.empty() && got_sum != expected_tree_blake3) {
            fail("PKG0007", "cached registry package '" + pkg_name + "' (" + version +
                                ") content does not match expected tree_checksum");
        }
        const fs::path out_dir = canon_dir(final_dir);
        origin_map()[out_dir] =
            RegistryOrigin{cfg.canonical_url, pkg_name, version, expected_archive_sha256, got_sum};
        return out_dir;
    }

    if (fetch == GitFetch::offline) {
        fail("PKG0002", "registry package '" + pkg_name + "' " + version +
                            " is not cached and --offline was requested");
    }
    if (fetch == GitFetch::unprepared) {
        fail("PKG0002", "registry package '" + pkg_name + "' " + version +
                            " is not fetched yet; run `agni fetch`");
    }

    const std::string url =
        cfg.dl_url + "/" + pkg_name + "/" + version + "/" + expected_archive_sha256 + ".tar.gz";
    const auto resp = http_request("GET", url, {}, nullptr, max_registry_archive_bytes);
    if (resp.status != 200) {
        fail("PKG0002", "failed to download registry archive for '" + pkg_name + "' " + version +
                            " (HTTP " + std::to_string(resp.status) +
                            "): " + body_error_hint(resp));
    }

    const std::string got_sha = crux::sha256_hex(
        std::string_view(reinterpret_cast<const char*>(resp.body.data()), resp.body.size()));
    if (got_sha != expected_archive_sha256) {
        fail("PKG0007", "archive_sha256 mismatch for '" + pkg_name + "' " + version +
                            ": expected " + expected_archive_sha256 + ", got " + got_sha);
    }

    TempDirGuard staging(reg_cache, "stage");
    unpack_verified_tar_gz(resp.body, staging.dir);
    const std::string got_tree = tree_checksum(staging.dir);
    if (!expected_tree_blake3.empty() && got_tree != expected_tree_blake3) {
        fail("PKG0007", "registry package '" + pkg_name + "' " + version +
                            " extracted tree checksum mismatch: expected " + expected_tree_blake3 +
                            ", got " + got_tree);
    }

    fs::create_directories(reg_cache, ec);
    fs::rename(staging.dir, final_dir, ec);
    if (ec) {
        if (fs::is_directory(final_dir, ec) && !fs::is_symlink(final_dir, ec)) {
            const std::string existing_tree = tree_checksum(final_dir);
            if (!expected_tree_blake3.empty() && existing_tree != expected_tree_blake3) {
                fail("PKG0007", "cached registry package tree mismatch");
            }
        } else {
            fail("PKG0002", "cannot commit staged registry package to " + final_dir.string());
        }
    } else {
        staging.dir.clear();
    }

    const fs::path out_dir = canon_dir(final_dir);
    origin_map()[out_dir] =
        RegistryOrigin{cfg.canonical_url, pkg_name, version, expected_archive_sha256, got_tree};
    return out_dir;
}

const RegistryOrigin* registry_origin(const fs::path& root) {
    if (const auto it = origin_map().find(root); it != origin_map().end()) {
        return &it->second;
    }
    std::error_code ec;
    const fs::path canon = fs::canonical(root, ec);
    if (!ec && !canon.empty()) {
        if (const auto it = origin_map().find(canon); it != origin_map().end()) {
            return &it->second;
        }
    }
    return nullptr;
}

PackedArchive pack_package_tar_gz(const fs::path& package_root) {
    const fs::path canonical_root = fs::canonical(package_root);
    const auto rules = load_gitignore(canonical_root);

    std::vector<std::pair<std::string, fs::path>> files;
    std::set<std::string> lower_paths;
    std::error_code ec;

    for (auto it = fs::recursive_directory_iterator(canonical_root, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec) {
            fail("PKG0002", "cannot inspect package tree while packing");
        }
        const std::string rel = it->path().lexically_relative(canonical_root).generic_string();
        const std::string base = it->path().filename().string();
        const bool is_dir = fs::is_directory(status);
        if (builtin_excluded_entry(rel, base, is_dir) || gitignored_by(rules, rel, base, is_dir)) {
            if (is_dir) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (fs::is_symlink(status)) {
            fail("PKG0001", "cannot publish package containing symlink: " + shown(rel));
        }
        if (!is_dir && !fs::is_regular_file(status)) {
            fail("PKG0001", "cannot publish special file: " + shown(rel));
        }
        if (fs::is_regular_file(status)) {
            const std::string clean = validate_archive_relpath(rel, false);
            if (!lower_paths.insert(ascii_lower(clean)).second) {
                fail("PKG0001", "package contains case-colliding file paths: " + shown(clean));
            }
            files.emplace_back(clean, it->path());
        }
    }
    if (ec) {
        fail("PKG0002", "cannot walk package directory " + canonical_root.string());
    }
    if (files.size() > max_registry_entries) {
        fail("PKG0001", "package exceeds maximum of 4096 packed files");
    }
    std::sort(files.begin(), files.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    PackedArchive packed;
    std::vector<uint8_t> tar;
    Hasher tree_hasher;
    tree_hasher.update("crux-git-tree-1\n");

    for (const auto& [rel, full_path] : files) {
        const auto sz = fs::file_size(full_path, ec);
        if (ec || sz > max_registry_single_file_bytes) {
            fail("PKG0001", "packed file exceeds 16 MiB limit or cannot be sized: " + shown(rel));
        }
        if (packed.uncompressed_bytes + static_cast<size_t>(sz) > max_registry_unpacked_bytes) {
            fail("PKG0001", "packed package exceeds 64 MiB uncompressed limit");
        }
        std::vector<uint8_t> data(static_cast<size_t>(sz));
        std::ifstream in(full_path, std::ios::binary);
        if (!in) {
            fail("PKG0002", "cannot read file for packing: " + shown(rel));
        }
        if (sz > 0) {
            in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(sz));
            if (!in) {
                fail("PKG0002", "failed reading file for packing: " + shown(rel));
            }
        }
        packed.uncompressed_bytes += data.size();
        packed.files.push_back(rel);

        tree_hasher.update(rel).update("\0", 1).update(std::to_string(data.size())).update("\0", 1);
        if (!data.empty()) {
            tree_hasher.update(data.data(), data.size());
        }

        // Split path into ustar prefix + name if possible, else emit PAX 'x' header.
        std::string_view hdr_name = rel;
        std::string_view hdr_prefix;
        bool need_pax = false;
        if (rel.size() > 100) {
            const auto slash = rel.rfind('/');
            if (slash != std::string::npos && slash <= 155 && rel.size() - slash - 1 <= 100 &&
                slash > 0) {
                hdr_prefix = std::string_view(rel).substr(0, slash);
                hdr_name = std::string_view(rel).substr(slash + 1);
            } else {
                need_pax = true;
            }
        }
        if (need_pax) {
            std::string body_kv;
            const std::string suffix = " path=" + rel + "\n";
            size_t total_len = suffix.size() + 2;
            while (std::to_string(total_len).size() + suffix.size() != total_len) {
                total_len = std::to_string(total_len).size() + suffix.size();
            }
            body_kv = std::to_string(total_len) + suffix;
            const std::string pax_name =
                "PaxHeader/" + rel.substr(0, std::min<size_t>(rel.size(), 80));
            append_tar_header(tar, pax_name, {}, 'x', body_kv.size());
            tar.insert(tar.end(), body_kv.begin(), body_kv.end());
            const size_t pad = (512 - (body_kv.size() % 512)) % 512;
            tar.insert(tar.end(), pad, 0);
            hdr_name = std::string_view(rel).substr(0, 100);
            hdr_prefix = {};
        }

        append_tar_header(tar, hdr_name, hdr_prefix, '0', data.size());
        if (!data.empty()) {
            tar.insert(tar.end(), data.begin(), data.end());
            const size_t pad = (512 - (data.size() % 512)) % 512;
            tar.insert(tar.end(), pad, 0);
        }
    }
    tar.insert(tar.end(), 1024, 0);

    packed.tree_blake3 = tree_hasher.hex_digest();
    packed.bytes = gzip_stored_deterministic(tar);
    if (packed.bytes.size() > max_registry_archive_bytes) {
        fail("PKG0001", "compressed package archive exceeds 10 MiB limit");
    }
    packed.archive_sha256 = crux::sha256_hex(
        std::string_view(reinterpret_cast<const char*>(packed.bytes.data()), packed.bytes.size()));
    return packed;
}

std::string registry_whoami(const RegistryConfig& cfg, const std::string& token) {
    if (!valid_bearer_token_syntax(token)) {
        fail("PKG0001", "registry token must be printable ASCII without whitespace");
    }
    const auto resp =
        http_request("GET", cfg.api_url + "/whoami", {{"Authorization", "Bearer " + token}},
                     nullptr, size_t{64} * 1024);
    if (resp.status == 401 || resp.status == 403) {
        fail("PKG0002", "registry token rejected (" + std::to_string(resp.status) +
                            "): " + body_error_hint(resp));
    }
    if (resp.status != 200) {
        fail("PKG0002", "failed to verify token at " + cfg.api_url + "/whoami (HTTP " +
                            std::to_string(resp.status) + "): " + body_error_hint(resp));
    }
    try {
        crux::lsp::Json j;
        try {
            j = crux::lsp::parse_json(json_text_view(resp.body));
        } catch (const crux::lsp::JsonError& err) {
            fail("PKG0002", std::string("malformed JSON from registry owners: ") + err.what());
        }
        if (const auto* login = j.string_at("github_login"); login && !login->empty()) {
            return *login;
        }
    } catch (...) {
        return "authenticated-user";
    }
    return "authenticated-user";
}

std::string registry_login_browser(const RegistryConfig& cfg) {
    const auto verifier = base64url_nopad(random_bytes(32));
    const auto sha_hex = crux::sha256_hex(verifier);
    const auto challenge = base64url_nopad(hex_decode_bytes(sha_hex));
    const auto state = base64url_nopad(random_bytes(24));

#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fail("PKG0002", "cannot initialize Winsock for browser login callback");
    }
    struct WsaGuard {
        ~WsaGuard() {
            WSACleanup();
        }
    } wsa_guard;
    SOCKET srv = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        fail("PKG0002", "cannot open loopback socket for browser login");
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
        fail("PKG0002", "cannot open loopback socket for browser login");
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
        fail("PKG0002", "cannot bind loopback listener for browser login");
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        fail("PKG0002", "cannot query loopback port");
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
        fail("PKG0002", "browser login timed out waiting for OAuth callback");
    }
    SOCKET cli = ::accept(srv, nullptr, nullptr);
    SockGuard cli_guard{cli};
    if (cli == INVALID_SOCKET) {
        fail("PKG0002", "failed to accept loopback login callback");
    }
#else
    pollfd pfd{srv, POLLIN, 0};
    if (::poll(&pfd, 1, 180 * 1000) <= 0) {
        fail("PKG0002", "browser login timed out waiting for OAuth callback");
    }
    int cli = ::accept(srv, nullptr, nullptr);
    SockGuard cli_guard{cli};
    if (cli < 0) {
        fail("PKG0002", "failed to accept loopback login callback");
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
        fail("PKG0002", "browser login callback failed state verification or lacked code");
    }

    const std::string ok_html =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n"
        "<html><body><h1>Agni login complete</h1><p>You can close this tab.</p></body></html>";
#ifdef _WIN32
    ::send(cli, ok_html.data(), static_cast<int>(ok_html.size()), 0);
#else
    ::send(cli, ok_html.data(), ok_html.size(), 0);
#endif

    auto body = crux::lsp::Json::object();
    body.set("code", crux::lsp::Json::string(code));
    body.set("code_verifier", crux::lsp::Json::string(verifier));
    body.set("loopback_port", crux::lsp::Json::number(port));
    body.set("token_name", crux::lsp::Json::string("agni-cli"));
    auto scopes = crux::lsp::Json::array();
    scopes.push(crux::lsp::Json::string("publish"));
    scopes.push(crux::lsp::Json::string("yank"));
    scopes.push(crux::lsp::Json::string("owner"));
    body.set("scopes", std::move(scopes));
    const std::string body_s = body.dump();
    const std::vector<uint8_t> body_bytes(body_s.begin(), body_s.end());

    const auto ex =
        http_request("POST", cfg.api_url + "/auth/exchange", {{"Content-Type", "application/json"}},
                     &body_bytes, size_t{64} * 1024);
    if (ex.status != 200) {
        fail("PKG0002", "PKCE exchange failed (HTTP " + std::to_string(ex.status) +
                            "): " + body_error_hint(ex));
    }
    crux::lsp::Json parsed;
    try {
        parsed = crux::lsp::parse_json(json_text_view(ex.body));
    } catch (const crux::lsp::JsonError& err) {
        fail("PKG0002", std::string("malformed JSON from registry exchange: ") + err.what());
    }
    const auto* tok = parsed.string_at("token");
    if (!tok || tok->empty()) {
        fail("PKG0002", "registry exchange response did not contain token");
    }
    save_registry_token(cfg, *tok);
    if (const auto* login = parsed.string_at("github_login"); login && !login->empty()) {
        return *login;
    }
    return registry_whoami(cfg, *tok);
}

std::string registry_login_device(const RegistryConfig& cfg) {
    const std::vector<uint8_t> empty_json{'{', '}'};
    const auto start =
        http_request("POST", cfg.api_url + "/auth/device/start",
                     {{"Content-Type", "application/json"}}, &empty_json, size_t{64} * 1024);
    if (start.status != 200) {
        fail("PKG0002", "device login start failed (HTTP " + std::to_string(start.status) +
                            "): " + body_error_hint(start));
    }
    crux::lsp::Json sj;
    try {
        sj = crux::lsp::parse_json(json_text_view(start.body));
    } catch (const crux::lsp::JsonError& err) {
        fail("PKG0002",
             std::string("malformed JSON from registry device flow start: ") + err.what());
    }
    const auto* dev_code = sj.string_at("device_code");
    const auto* user_code = sj.string_at("user_code");
    const auto* verify_uri = sj.string_at("verification_uri");
    if (!dev_code || !user_code || !verify_uri) {
        fail("PKG0002", "malformed device flow start response from registry");
    }
    const int64_t interval_s = std::max<int64_t>(1, sj.integer_at("interval").value_or(5));
    std::cerr << "Visit " << shown(*verify_uri) << " and enter code: " << shown(*user_code) << "\n";

    for (int attempt = 0; attempt < 60; ++attempt) {
        auto pj = crux::lsp::Json::object();
        pj.set("device_code", crux::lsp::Json::string(*dev_code));
        pj.set("token_name", crux::lsp::Json::string("agni-cli"));
        const std::string p_str = pj.dump();
        const std::vector<uint8_t> p_bytes(p_str.begin(), p_str.end());

        const auto poll =
            http_request("POST", cfg.api_url + "/auth/device/poll",
                         {{"Content-Type", "application/json"}}, &p_bytes, size_t{64} * 1024);
        if (poll.status == 200) {
            crux::lsp::Json res;
            try {
                res = crux::lsp::parse_json(json_text_view(poll.body));
            } catch (const crux::lsp::JsonError& err) {
                fail("PKG0002",
                     std::string("malformed JSON from registry device flow poll: ") + err.what());
            }
            if (const auto* tok = res.string_at("token"); tok && !tok->empty()) {
                save_registry_token(cfg, *tok);
                if (const auto* login = res.string_at("github_login"); login && !login->empty()) {
                    return *login;
                }
                return registry_whoami(cfg, *tok);
            }
            const auto* status = res.string_at("status");
            if (!status || (*status != "pending" && *status != "authorization_pending")) {
                fail("PKG0002", "device flow poll failed: " + body_error_hint(poll));
            }
        } else if (poll.status != 202 && poll.status != 400 && poll.status != 428) {
            fail("PKG0002", "device flow poll failed (HTTP " + std::to_string(poll.status) +
                                "): " + body_error_hint(poll));
        }
#ifdef _WIN32
        Sleep(static_cast<DWORD>(interval_s * 1000));
#else
        sleep(static_cast<unsigned>(interval_s));
#endif
    }
    fail("PKG0002", "device flow login timed out");
}

PublishSummary registry_publish(const fs::path& project_root, const std::string& registry_opt,
                                bool dry_run, bool allow_dirty) {
    const fs::path root = fs::canonical(project_root);
    const auto manifest_opt = find_manifest_file(root);
    if (!manifest_opt) {
        fail("PKG0002", "no agni.toml or crux.toml found in " + root.string());
    }
    std::ifstream mf(*manifest_opt, std::ios::binary);
    if (!mf) {
        fail("PKG0002", "cannot read manifest " + manifest_opt->string());
    }
    std::ostringstream ss;
    ss << mf.rdbuf();
    toml::table manifest;
    try {
        manifest = toml::parse(ss.str(), manifest_opt->string());
    } catch (const toml::parse_error& err) {
        fail("PKG0001", "invalid TOML in manifest: " + std::string(err.description()));
    }

    const auto* pkg = manifest["package"].as_table();
    if (!pkg) {
        fail("PKG0001", "publish requires [package] table");
    }
    const auto* name = (*pkg)["name"].as_string();
    const auto* version = (*pkg)["version"].as_string();
    const auto* desc = (*pkg)["description"].as_string();
    const auto* lic = (*pkg)["license"].as_string();
    if (!name || !valid_registry_package_name(name->get())) {
        fail("PKG0001", "invalid or missing [package].name for publishing (1..64 lowercase ASCII "
                        "[a-z][a-z0-9_-]*, no --/__ or trailing -/_)");
    }
    if (!version || !parse_semver(version->get()) ||
        version->get().find('+') != std::string::npos) {
        fail("PKG0001",
             "invalid or missing [package].version for publishing (SemVer X.Y.Z without +build)");
    }
    if (!desc || trim_copy(desc->get()).empty()) {
        fail("PKG0001", "publish requires non-empty [package].description");
    }
    if (!lic || trim_copy(lic->get()).empty()) {
        fail("PKG0001", "publish requires non-empty [package].license");
    }

    if (const auto* deps = manifest["dependencies"].as_table()) {
        for (const auto& [alias, node] : *deps) {
            if (const auto* tbl = node.as_table()) {
                if (tbl->contains("path") || tbl->contains("git")) {
                    fail("PKG0001",
                         "published packages cannot have `path` or `git` dependencies ('" +
                             std::string(alias.str()) + "')");
                }
            }
        }
    }

    if (!allow_dirty) {
        std::error_code ec;
        fs::path probe = root;
        fs::path git_root;
        for (;;) {
            if (fs::exists(probe / ".git", ec)) {
                git_root = std::move(probe);
                break;
            }
            if (probe == probe.parent_path()) {
                break;
            }
            probe = probe.parent_path();
        }
        if (!git_root.empty()) {
            const auto out = capture_process({"git", "-C", root.string(), "status", "--porcelain",
                                              "--untracked-files=normal", "."},
                                             size_t{64} * 1024);
            if (out.exit_code == 0 && !trim_copy(out.out).empty()) {
                fail("PKG0001",
                     "working tree has uncommitted changes; commit or pass --allow-dirty");
            }
        }
    }

    const PackedArchive packed = pack_package_tar_gz(root);
    const RegistryConfig cfg = resolve_registry_config(root, registry_opt, dry_run, !dry_run);

    PublishSummary summary;
    summary.name = name->get();
    summary.version = version->get();
    summary.registry = cfg.canonical_url;
    summary.archive_sha256 = packed.archive_sha256;
    summary.tree_blake3 = packed.tree_blake3;
    summary.uncompressed_bytes = packed.uncompressed_bytes;
    summary.compressed_bytes = packed.bytes.size();
    summary.files = packed.files;
    summary.dry_run = dry_run;

    if (dry_run) {
        return summary;
    }

    const auto tok = load_registry_token(cfg);
    if (!tok) {
        fail("PKG0002", "not logged in to " + cfg.canonical_url + "; run `agni login`");
    }

    const std::string put_url =
        cfg.api_url + "/packages/" + url_encode(summary.name) + "/" + url_encode(summary.version);
    const auto resp = http_request("PUT", put_url,
                                   {{"Authorization", "Bearer " + *tok},
                                    {"Content-Type", "application/gzip"},
                                    {"X-Archive-Sha256", packed.archive_sha256}},
                                   &packed.bytes, size_t{256} * 1024);

    if (resp.status == 409) {
        fail("PKG0001", "publish rejected (409 Conflict): " + body_error_hint(resp));
    }
    if (resp.status == 400 || resp.status == 413) {
        fail("PKG0001",
             "publish rejected (" + std::to_string(resp.status) + "): " + body_error_hint(resp));
    }
    if (resp.status == 401 || resp.status == 403 || resp.status == 429 || resp.status < 200 ||
        resp.status >= 300) {
        fail("PKG0002",
             "publish failed (HTTP " + std::to_string(resp.status) + "): " + body_error_hint(resp));
    }
    return summary;
}

void registry_yank(const RegistryConfig& cfg, const std::string& pkg_name,
                   const std::string& version, bool undo, const std::string& reason) {
    if (!valid_registry_package_name(pkg_name) || !parse_semver(version)) {
        fail("PKG0001", "yank requires <pkg>@<version> with valid package name and SemVer");
    }
    const auto tok = load_registry_token(cfg);
    if (!tok) {
        fail("PKG0002", "not logged in to " + cfg.canonical_url + "; run `agni login`");
    }
    const std::string url = cfg.api_url + "/packages/" + url_encode(pkg_name) + "/" +
                            url_encode(version) + (undo ? "/unyank" : "/yank");
    auto body = crux::lsp::Json::object();
    if (!reason.empty() && !undo) {
        body.set("reason", crux::lsp::Json::string(reason));
    }
    const std::string body_s = body.dump();
    const std::vector<uint8_t> body_bytes(body_s.begin(), body_s.end());
    const auto resp = http_request(
        "POST", url, {{"Authorization", "Bearer " + *tok}, {"Content-Type", "application/json"}},
        &body_bytes, size_t{64} * 1024);
    if (resp.status < 200 || resp.status >= 300) {
        fail("PKG0002", std::string(undo ? "unyank" : "yank") + " failed (HTTP " +
                            std::to_string(resp.status) + "): " + body_error_hint(resp));
    }
}

std::vector<std::pair<std::string, std::string>> registry_owners(const RegistryConfig& cfg,
                                                                 const std::string& pkg_name) {
    if (!valid_registry_package_name(pkg_name)) {
        fail("PKG0001", "invalid registry package name: " + shown(pkg_name));
    }
    std::vector<std::pair<std::string, std::string>> headers;
    if (const auto tok = load_registry_token(cfg)) {
        headers.emplace_back("Authorization", "Bearer " + *tok);
    }
    const std::string url = cfg.api_url + "/packages/" + url_encode(pkg_name) + "/owners";
    const auto resp = http_request("GET", url, headers, nullptr, size_t{64} * 1024);
    if (resp.status != 200) {
        fail("PKG0002", "failed to list owners for '" + pkg_name + "' (HTTP " +
                            std::to_string(resp.status) + "): " + body_error_hint(resp));
    }
    crux::lsp::Json j;
    try {
        j = crux::lsp::parse_json(json_text_view(resp.body));
    } catch (const crux::lsp::JsonError& err) {
        fail("PKG0002", std::string("malformed JSON from registry owners: ") + err.what());
    }
    std::vector<std::pair<std::string, std::string>> out;
    const auto* arr = j.is_array() ? &j : j.get("owners");
    if (arr && arr->is_array()) {
        for (const auto& item : arr->items()) {
            if (item.is_object()) {
                const auto* login = item.string_at("github_login");
                const auto* added = item.string_at("added_at");
                if (login) {
                    out.emplace_back(*login, added ? *added : std::string{});
                }
            }
        }
    }
    return out;
}

void registry_owner_mutate(const RegistryConfig& cfg, const std::string& pkg_name,
                           const std::string& github_login, bool add) {
    if (!valid_registry_package_name(pkg_name) || github_login.empty() ||
        github_login.size() > 64) {
        fail("PKG0001", "invalid package name or GitHub login for owner update");
    }
    const auto tok = load_registry_token(cfg);
    if (!tok) {
        fail("PKG0002", "not logged in to " + cfg.canonical_url + "; run `agni login`");
    }
    if (add) {
        auto body = crux::lsp::Json::object();
        body.set("github_login", crux::lsp::Json::string(github_login));
        const std::string body_s = body.dump();
        const std::vector<uint8_t> body_bytes(body_s.begin(), body_s.end());
        const auto resp = http_request(
            "POST", cfg.api_url + "/packages/" + url_encode(pkg_name) + "/owners",
            {{"Authorization", "Bearer " + *tok}, {"Content-Type", "application/json"}},
            &body_bytes, size_t{64} * 1024);
        if (resp.status < 200 || resp.status >= 300) {
            fail("PKG0002", "failed to add owner '" + github_login + "' (HTTP " +
                                std::to_string(resp.status) + "): " + body_error_hint(resp));
        }
    } else {
        const auto resp =
            http_request("DELETE",
                         cfg.api_url + "/packages/" + url_encode(pkg_name) + "/owners/" +
                             url_encode(github_login),
                         {{"Authorization", "Bearer " + *tok}}, nullptr, size_t{64} * 1024);
        if (resp.status < 200 || resp.status >= 300) {
            fail("PKG0002", "failed to remove owner '" + github_login + "' (HTTP " +
                                std::to_string(resp.status) + "): " + body_error_hint(resp));
        }
    }
}

} // namespace crux::project
