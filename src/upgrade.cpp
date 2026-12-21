#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "platform/VendorCatalog.hpp"
#include "config.hpp"
#include "diagnostic_render.hpp"
#include "git_source.hpp"
#include "protocol/Json.hpp"
#include "platform/Environment.hpp"
#include "platform/Subprocess.hpp"
#include "package/Error.hpp"
#include <filesystem>
#include "support/ToolName.hpp"
#include "upgrade.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <expected>
#include <fstream>
#include <iostream>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace Agni::project {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view default_upgrade_repo = "willramanand/agni";
constexpr std::string_view default_github_api_url = "https://api.github.com";
constexpr size_t max_upgrade_url_bytes = 2048;
constexpr size_t max_api_response_bytes = size_t{4} * 1024 * 1024;
constexpr size_t max_checksum_file_bytes = size_t{1} * 1024 * 1024;
constexpr size_t max_archive_download_bytes = size_t{512} * 1024 * 1024;
constexpr size_t max_archive_entries = 32768;
constexpr unsigned upgrade_http_timeout_ms = 300 * 1000;

std::unexpected<Error> make_error(const std::string& code, const std::string& message) {
    return std::unexpected(Error(code, message));
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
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

std::string shown(std::string_view text) {
    std::string out(text.substr(0, 256));
    std::replace_if(
        out.begin(), out.end(),
        [](char c) {
            const auto b = static_cast<unsigned char>(c);
            return c != '\n' && (b < 0x20 || b >= 0x7f);
        },
        '?');
    return out;
}

bool is_hex64(std::string_view text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
           });
}

uint64_t next_nonce() {
    std::random_device rd;
    return (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
}

#ifdef _WIN32
std::optional<fs::path> abs_env_path(const char* name) {
    const auto v = TryEnvironmentValue(name);
    if (!v || !*v || (*v)->empty()) {
        return std::nullopt;
    }
    fs::path p(**v);
    return p.is_absolute() ? std::optional<fs::path>(p) : std::nullopt;
}
#endif

std::optional<fs::path> abs_agni_env_path(const char* suffix) {
    const auto v = TryAgniEnv(suffix);
    if (!v || !*v || (*v)->empty()) {
        return std::nullopt;
    }
    fs::path p(**v);
    return p.is_absolute() ? std::optional<fs::path>(p) : std::nullopt;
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

bool valid_upgrade_url(std::string_view url, bool allow_loopback_http) {
    if (url.empty() || url.size() > max_upgrade_url_bytes) {
        return false;
    }
    for (char c : url) {
        const auto b = static_cast<unsigned char>(c);
        if (b <= 0x20 || b >= 0x7f || c == '\\' || c == '@' || c == '#' ||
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
    if (allow_loopback_http && url.starts_with("http://")) {
        return is_loopback_http(url.substr(7));
    }
    return false;
}

std::string strip_trailing_slashes(std::string_view url) {
    std::string out(url);
    while (out.size() > 8 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

bool valid_repo_slug(std::string_view repo) {
    if (repo.empty() || repo.size() > 256) {
        return false;
    }
    const auto slash = repo.find('/');
    if (slash == std::string_view::npos || repo.find('/', slash + 1) != std::string_view::npos) {
        return false;
    }
    const auto owner = repo.substr(0, slash);
    const auto name = repo.substr(slash + 1);
    auto valid_part = [](std::string_view part) {
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        for (char c : part) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.')) {
                return false;
            }
        }
        return true;
    };
    return valid_part(owner) && valid_part(name);
}

std::string strip_leading_v(std::string_view ver) {
    if (!ver.empty() && (ver.front() == 'v' || ver.front() == 'V')) {
        ver.remove_prefix(1);
    }
    return std::string(ver);
}

std::string normalize_current_version(std::string_view raw) {
    std::string v = strip_leading_v(raw);
    constexpr std::string_view suffix = "-prototype";
    if (v.ends_with(suffix)) {
        v.resize(v.size() - suffix.size());
    }
    return v;
}

std::string_view platform_slug() {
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

std::string_view platform_archive_ext() {
#ifdef _WIN32
    return ".zip";
#else
    return ".tar.gz";
#endif
}

fs::path upgrade_scratch_parent() {
    if (const auto root = try_git_cache_root()) {
        return root->parent_path() / "upgrade-tmp";
    }
    std::error_code ec;
    auto sys_tmp = fs::temp_directory_path(ec);
    if (!ec && !sys_tmp.empty()) {
        return sys_tmp / "agni-upgrade-tmp";
    }
    auto cwd = fs::current_path(ec);
    return (ec ? fs::path(".") : cwd) / ".agni-upgrade-tmp";
}

struct TempDirGuard {
    fs::path dir;
    explicit TempDirGuard(fs::path path) : dir(std::move(path)) {}
    static std::expected<TempDirGuard, Error> Create(const fs::path& parent,
                                                     std::string_view tag) {
        std::error_code ec;
        fs::create_directories(parent, ec);
        for (int attempt = 0; attempt < 32; ++attempt) {
            fs::path cand = parent / (std::string(tag) + "-" + std::to_string(next_nonce()));
            if (fs::create_directory(cand, ec) && !ec) {
                return TempDirGuard(std::move(cand));
            }
        }
        return make_error("PKG0002", "cannot allocate temporary directory under " + parent.string());
    }
    TempDirGuard(TempDirGuard&& other) noexcept : dir(std::exchange(other.dir, {})) {}
    TempDirGuard& operator=(TempDirGuard&& other) noexcept {
        if (this != &other) {
            if (!dir.empty()) {
                std::error_code ec;
                fs::remove_all(dir, ec);
            }
            dir = std::exchange(other.dir, {});
        }
        return *this;
    }
    ~TempDirGuard() {
        if (!dir.empty()) {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    }
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
};

std::expected<std::string, Error> find_program(const char* agni_env_suffix, const char* exe_name,
                                               const char* win_sys32_name,
                                               const char* missing_msg) {
    if (const auto chosen = abs_agni_env_path(agni_env_suffix)) {
        return chosen->string();
    }
#ifdef _WIN32
    constexpr char sep = ';';
#else
    constexpr char sep = ':';
#endif
    const auto path_env =
        TryEnvironmentValue("PATH").value_or(std::nullopt).value_or(std::string{});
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
        const auto cand = fs::path(dir) / exe_name;
        if (cand.is_absolute() && fs::is_regular_file(cand, ec)) {
            return cand.string();
        }
    }
#ifdef _WIN32
    if (win_sys32_name != nullptr) {
        if (const auto sys = abs_env_path("SystemRoot")) {
            std::error_code ec;
            const auto sys_exe = *sys / "System32" / win_sys32_name;
            if (fs::is_regular_file(sys_exe, ec)) {
                return sys_exe.string();
            }
        }
    }
#else
    (void)win_sys32_name;
#endif
    return make_error("PKG0002", missing_msg);
}

std::expected<std::string, Error> find_curl_program() {
#ifdef _WIN32
    return find_program("CURL", "curl.exe", "curl.exe",
                        "upgrade requires `curl` on PATH (or an absolute AGNI_CURL)");
#else
    return find_program("CURL", "curl", nullptr,
                        "upgrade requires `curl` on PATH (or an absolute AGNI_CURL)");
#endif
}

std::expected<std::string, Error> find_tar_program() {
#ifdef _WIN32
    return find_program("TAR", "tar.exe", "tar.exe",
                        "upgrade requires `tar` on PATH (or an absolute AGNI_TAR)");
#else
    return find_program("TAR", "tar", nullptr,
                        "upgrade requires `tar` on PATH (or an absolute AGNI_TAR)");
#endif
}

std::expected<std::string, Error> escape_curl_cfg(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 4);
    out.push_back('"');
    for (char c : value) {
        const auto b = static_cast<unsigned char>(c);
        if (b < 0x20 || b == 0x7f) {
            return make_error("PKG0001", "upgrade URL/header contains illegal control characters");
        }
        if (c == '\\' || c == '"') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

struct DownloadResponse {
    int status = 0;
    fs::path file_path;
};

std::expected<DownloadResponse, Error>
http_get_to_file(const std::string& url, const fs::path& out_path, const fs::path& hdr_path,
                 const std::vector<std::pair<std::string, std::string>>& headers, size_t max_bytes,
                 bool allow_loopback_http) {
    if (!valid_upgrade_url(url, allow_loopback_http)) {
        return make_error("PKG0001", "invalid or insecure upgrade URL: " + shown(url));
    }
    const auto curl_exe = find_curl_program();
    if (!curl_exe) {
        return std::unexpected(curl_exe.error());
    }

    const auto esc_url = escape_curl_cfg(url);
    const auto esc_hdr = escape_curl_cfg(hdr_path.string());
    const auto esc_out = escape_curl_cfg(out_path.string());
    if (!esc_url) {
        return std::unexpected(esc_url.error());
    }
    if (!esc_hdr) {
        return std::unexpected(esc_hdr.error());
    }
    if (!esc_out) {
        return std::unexpected(esc_out.error());
    }

    std::string cfg;
    cfg += "url = " + *esc_url + "\n";
    cfg += "request = \"GET\"\n";
    cfg += "silent\nshow-error\n";
    cfg += "location\n";
    cfg += "connect-timeout = 15\n";
    cfg += "max-time = 300\n";
    cfg += "max-redirs = 10\n";
    if (allow_loopback_http) {
        cfg += "proto = \"=http,https\"\n";
        cfg += "proto-redir = \"=http,https\"\n";
    } else {
        cfg += "proto = \"=https\"\n";
        cfg += "proto-redir = \"=https\"\n";
    }
    cfg += "max-filesize = " + std::to_string(max_bytes) + "\n";
    cfg += "dump-header = " + *esc_hdr + "\n";
    cfg += "output = " + *esc_out + "\n";
    cfg += "write-out = \"%{http_code}\"\n";
    for (const auto& [k, v] : headers) {
        std::string hdr_line = k;
        hdr_line += ": ";
        hdr_line += v;
        const auto esc_line = escape_curl_cfg(hdr_line);
        if (!esc_line) {
            return std::unexpected(esc_line.error());
        }
        cfg += "header = ";
        cfg += *esc_line;
        cfg += '\n';
    }

    static const std::vector<std::string> strip_env = {"AGNI_REGISTRY_TOKEN",
                                                       "CRUX_REGISTRY_TOKEN"};
    const auto res = TryCaptureProcess({*curl_exe, "--config", "-"}, size_t{64} * 1024, false,
                                       upgrade_http_timeout_ms, &cfg, &strip_env);
    if (!res) {
        return make_error("PKG0002", "HTTP request failed for " + shown(url) + ": " +
                                         shown(res.error()));
    }
    if (res->m_ExitCode != 0) {
        return make_error("PKG0002",
                          "HTTP request failed for " + shown(url) + ": " + shown(res->m_Err));
    }

    DownloadResponse resp;
    resp.file_path = out_path;
    const std::string code_str = trim_copy(res->m_Out);
    if (!code_str.empty()) {
        int parsed = 0;
        const auto fc =
            std::from_chars(code_str.data(), code_str.data() + code_str.size(), parsed);
        resp.status = (fc.ec == std::errc() && fc.ptr == code_str.data() + code_str.size())
                          ? parsed
                          : 0;
    }
    std::error_code ec;
    if (fs::is_regular_file(out_path, ec)) {
        const auto sz = fs::file_size(out_path, ec);
        if (ec || sz > max_bytes) {
            return make_error("PKG0007", "downloaded response exceeds size limit for " + shown(url));
        }
    }
    return resp;
}

std::expected<std::string, Error> read_file_bounded(const fs::path& path, size_t max_bytes) {
    std::error_code ec;
    const auto sz = fs::file_size(path, ec);
    if (ec || sz > max_bytes) {
        return make_error("PKG0007", "file exceeds size limit or cannot be read: " + path.string());
    }
    std::string out(static_cast<size_t>(sz), '\0');
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return make_error("PKG0002", "cannot open file: " + path.string());
    }
    if (sz > 0) {
        in.read(out.data(), static_cast<std::streamsize>(sz));
        if (!in) {
            return make_error("PKG0002", "cannot read file: " + path.string());
        }
    }
    return out;
}

std::string body_error_hint(const fs::path& body_path) {
    std::error_code ec;
    if (!fs::is_regular_file(body_path, ec)) {
        return {};
    }
    const auto sz = fs::file_size(body_path, ec);
    if (ec || sz == 0) {
        return {};
    }
    const size_t n = static_cast<size_t>(std::min<uintmax_t>(sz, 4096));
    std::string text(n, '\0');
    std::ifstream in(body_path, std::ios::binary);
    if (!in) {
        return {};
    }
    in.read(text.data(), static_cast<std::streamsize>(n));
    text.resize(static_cast<size_t>(in.gcount()));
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

std::optional<std::string> find_sha256_in_sums(std::string_view sums_text,
                                               std::string_view target_filename) {
    size_t pos = 0;
    while (pos <= sums_text.size()) {
        size_t end = sums_text.find('\n', pos);
        if (end == std::string_view::npos) {
            end = sums_text.size();
        }
        const std::string line = trim_copy(sums_text.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty() || line.front() == '#') {
            continue;
        }
        if (line.size() < 66) {
            continue;
        }
        const std::string_view digest = std::string_view(line).substr(0, 64);
        if (!is_hex64(digest)) {
            continue;
        }
        size_t p = 64;
        if (line[p] != ' ' && line[p] != '\t') {
            continue;
        }
        while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) {
            ++p;
        }
        if (p < line.size() && line[p] == '*') {
            ++p;
        }
        std::string_view fname = std::string_view(line).substr(p);
        if (fname.starts_with("./")) {
            fname.remove_prefix(2);
        }
        if (fname == target_filename) {
            return ascii_lower(digest);
        }
    }
    return std::nullopt;
}

std::expected<void, Error> validate_archive_entry_path(std::string_view raw) {
    std::string_view s = raw;
    if (!s.empty() && s.back() == '\r') {
        s.remove_suffix(1);
    }
    if (s.empty()) {
        return {};
    }
    while (s.ends_with('/')) {
        s.remove_suffix(1);
    }
    if (s.empty() || s == ".") {
        return {};
    }
    if (s.starts_with("./")) {
        s.remove_prefix(2);
    }
    if (s.empty()) {
        return {};
    }
    if (s.front() == '/' || s.front() == '\\') {
        return make_error("PKG0007", "archive entry path escapes root: " + shown(raw));
    }
    if (s.find('\\') != std::string_view::npos || s.find(':') != std::string_view::npos) {
        return make_error("PKG0007",
                          "archive entry path contains forbidden characters: " + shown(raw));
    }
    for (size_t start = 0; start <= s.size();) {
        size_t end = s.find('/', start);
        if (end == std::string_view::npos) {
            end = s.size();
        }
        const std::string_view seg = s.substr(start, end - start);
        if (seg == "..") {
            return make_error("PKG0007", "archive entry path contains '..': " + shown(raw));
        }
        if (end == s.size()) {
            break;
        }
        start = end + 1;
    }
    return {};
}

std::expected<void, Error> extract_archive_checked(const fs::path& archive_path,
                                                   const fs::path& extract_dir) {
    const auto tar_exe = find_tar_program();
    if (!tar_exe) {
        return std::unexpected(tar_exe.error());
    }
#ifdef _WIN32
    const char* list_flag = "-tf";
    const char* verbose_flag = "-tvf";
    const char* extract_flag = "-xf";
#else
    const char* list_flag = "-tzf";
    const char* verbose_flag = "-tvzf";
    const char* extract_flag = "-xzf";
#endif

    // 1. Validate all entry paths before extraction.
    const auto list_res =
        TryCaptureProcess({*tar_exe, list_flag, archive_path.string()}, size_t{8} * 1024 * 1024,
                          false, upgrade_http_timeout_ms);
    if (!list_res) {
        return make_error("PKG0007", "cannot inspect release archive: " + shown(list_res.error()));
    }
    if (list_res->m_ExitCode != 0) {
        return make_error("PKG0007", "cannot inspect release archive: " + shown(list_res->m_Err));
    }
    size_t entry_count = 0;
    {
        std::istringstream iss(list_res->m_Out);
        std::string line;
        while (std::getline(iss, line)) {
            if (++entry_count > max_archive_entries) {
                return make_error("PKG0007", "release archive exceeds maximum entry count");
            }
            if (const auto ok = validate_archive_entry_path(line); !ok) {
                return ok;
            }
        }
    }

    // 2. Reject symlinks / hardlinks / special files before extracting.
    const auto vlist_res =
        TryCaptureProcess({*tar_exe, verbose_flag, archive_path.string()},
                          size_t{16} * 1024 * 1024, false, upgrade_http_timeout_ms);
    if (!vlist_res) {
        return make_error("PKG0007",
                          "cannot inspect release archive metadata: " + shown(vlist_res.error()));
    }
    if (vlist_res->m_ExitCode != 0) {
        return make_error("PKG0007",
                          "cannot inspect release archive metadata: " + shown(vlist_res->m_Err));
    }
    {
        std::istringstream iss(vlist_res->m_Out);
        std::string line;
        while (std::getline(iss, line)) {
            if (line.empty() || line == "\r") {
                continue;
            }
            if (line.front() != '-' && line.front() != 'd') {
                return make_error("PKG0007", "release archive contains unsupported non-file entry");
            }
        }
    }

    // 3. Extract into isolated temporary directory.
    std::error_code ec;
    fs::create_directories(extract_dir, ec);
    if (ec) {
        return make_error("PKG0002", "cannot create extraction directory " + extract_dir.string());
    }
    const auto ext_res = TryCaptureProcess(
        {*tar_exe, extract_flag, archive_path.string(), "-C", extract_dir.string()},
        size_t{1024} * 1024, false, upgrade_http_timeout_ms);
    if (!ext_res) {
        return make_error("PKG0007", "failed to extract release archive: " + shown(ext_res.error()));
    }
    if (ext_res->m_ExitCode != 0) {
        return make_error("PKG0007", "failed to extract release archive: " + shown(ext_res->m_Err));
    }

    // 4. Verify no symlinks landed in extract_dir.
    for (fs::recursive_directory_iterator
             it(extract_dir, fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        const auto st = fs::symlink_status(it->path(), ec);
        if (ec || st.type() == fs::file_type::symlink) {
            return make_error("PKG0007", "extracted archive contains forbidden symbolic link");
        }
    }
    if (ec) {
        return make_error("PKG0007", "failed to scan extracted archive tree");
    }
    return {};
}

std::expected<fs::path, Error> locate_payload_root(const fs::path& extract_dir) {
    std::error_code ec;
    if (fs::is_directory(extract_dir / "bin", ec)) {
        return extract_dir;
    }
    std::vector<fs::path> dirs;
    size_t files = 0;
    for (fs::directory_iterator it(extract_dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (it->is_directory(entry_ec)) {
            dirs.push_back(it->path());
        } else {
            ++files;
        }
    }
    if (files == 0 && dirs.size() == 1 && fs::is_directory(dirs[0] / "bin", ec)) {
        return dirs[0];
    }
    return make_error("PKG0007", "release archive does not contain expected bin/ directory");
}

std::expected<void, Error> copy_file_with_perms(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    fs::copy_file(src, dst, fs::copy_options::none, ec);
    if (ec) {
        return make_error("PKG0003", "cannot stage file " + dst.string() + ": " + ec.message());
    }
#ifndef _WIN32
    const auto st = fs::status(src, ec);
    if (!ec) {
        fs::permissions(dst, st.permissions(), fs::perm_options::replace, ec);
    }
#endif
    return {};
}

std::expected<void, Error> copy_dir_recursive(const fs::path& src_dir, const fs::path& dst_dir) {
    std::error_code ec;
    fs::create_directories(dst_dir, ec);
    if (ec) {
        return make_error("PKG0003",
                          "cannot create directory " + dst_dir.string() + ": " + ec.message());
    }
    for (fs::recursive_directory_iterator it(src_dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto rel = it->path().lexically_relative(src_dir);
        const fs::path target = dst_dir / rel;
        const auto st = fs::symlink_status(it->path(), ec);
        if (ec || st.type() == fs::file_type::symlink) {
            return make_error("PKG0007",
                              "refusing symbolic link in upgrade payload: " + rel.string());
        }
        if (st.type() == fs::file_type::directory) {
            fs::create_directories(target, ec);
            if (ec) {
                return make_error("PKG0003", "cannot create directory " + target.string());
            }
        } else if (st.type() == fs::file_type::regular) {
            fs::create_directories(target.parent_path(), ec);
            if (ec) {
                return make_error("PKG0003", "cannot create parent directory for " + target.string());
            }
            if (const auto ok = copy_file_with_perms(it->path(), target); !ok) {
                return ok;
            }
        } else {
            return make_error("PKG0007", "unexpected upgrade entry: " + rel.string());
        }
    }
    if (ec) {
        return make_error("PKG0003",
                          "cannot iterate directory " + src_dir.string() + ": " + ec.message());
    }
    return {};
}

// Validate the extracted package before touching the installation. The release producer
// checks exact source and archive bytes. The updater also needs a complete runnable layout.
std::expected<void, Error> require_asset(const fs::path& path) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(path, ec)) || fs::file_size(path, ec) == 0 || ec) {
        return make_error("PKG0007", "missing or empty release file: " + path.string());
    }
    return {};
}

std::expected<void, Error> check_payload(const fs::path& payload, const fs::path& tool) {
    const auto bin = payload / "bin";
    if (const auto ok = require_asset(bin / tool); !ok) {
        return ok;
    }
    std::error_code ec;
    for (fs::directory_iterator it(bin, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            return make_error("PKG0007", "cannot inspect release bin directory: " + ec.message());
        }
        if (it->path().filename() != tool) {
            return make_error("PKG0007",
                              "unexpected release bin entry: " + it->path().filename().string());
        }
    }
    if (ec) {
        return make_error("PKG0007", "cannot inspect release bin directory: " + ec.message());
    }
    if (fs::exists(payload / "stdlib", ec)) {
        return make_error("PKG0007", "expected the standard library under share/agni/stdlib");
    }
    for (const char* name :
         {"share/agni/stdlib/std/math.agni", "share/agni/debug/crux.natvis",
          "share/agni/debug/crux_lldb.py", "share/agni/debug/crux_gdb.py",
          "share/licenses/agni/tomlplusplus/LICENSE", "share/licenses/agni/tomlplusplus/NOTICE.md",
          "share/licenses/agni/LICENSE-LLVM.txt", "share/licenses/agni/LICENSE-compiler-rt.txt",
          "share/licenses/agni/LICENSE-llvm-libc.txt", "share/licenses/agni/LICENSE-CORE-MATH.txt",
          "share/licenses/agni/LICENSE-BLAKE3.txt"}) {
        if (const auto ok = require_asset(payload / name); !ok) {
            return ok;
        }
    }
    // Same required set as scripts/stage_vendors.py. Read DEPS and ARCHIVES with the
    // actual linker rules, always from this payload, even with a development stage set.
    const auto vendor = payload / "lib/agni/vendor";
    const auto inputs =
        Agni::VendorLinkInputs({"argon2", "aws-lc", "blake3", "c-ares", "llhttp", "lz4",
                                  "nghttp2", "ngtcp2", "sqlite", "zlib-ng", "zstd"},
                                 vendor);
    if (!inputs.m_Error.empty()) {
        return make_error("PKG0007", "incomplete release vendor data: " + inputs.m_Error);
    }
    for (const auto& name : inputs.m_Libs) {
        if (const auto ok = require_asset(vendor / name / "NOTICE.txt"); !ok) {
            return ok;
        }
    }
    for (const auto& archive : inputs.m_Archives) {
        if (const auto ok = require_asset(archive); !ok) {
            return ok;
        }
    }
    return {};
}

// Check each parent before inspecting its children. The installation may share a prefix
// with unrelated programs, including a user-owned bin directory.
std::expected<bool, Error> installed_entry(const fs::path& prefix, const fs::path& relative,
                                           fs::file_type expected) {
    auto path = prefix;
    for (const auto& part : relative) {
        path /= part;
        std::error_code ec;
        const auto type = fs::symlink_status(path, ec).type();
        if (type == fs::file_type::not_found &&
            (!ec || ec == std::errc::no_such_file_or_directory)) {
            return false;
        }
        const auto wanted = path == prefix / relative ? expected : fs::file_type::directory;
        if (ec || type != wanted) {
            return make_error("PKG0003", "unexpected install path: " + path.string());
        }
#ifdef _WIN32
        const auto attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            return make_error("PKG0003",
                              "refusing linked or inaccessible install path: " + path.string());
        }
#endif
    }
    return true;
}

bool matching_files(const fs::path& a, const fs::path& b) {
    std::ifstream left(a, std::ios::binary);
    std::ifstream right(b, std::ios::binary);
    std::array<char, 32768> x{}, y{};
    while (left && right) {
        left.read(x.data(), static_cast<std::streamsize>(x.size()));
        right.read(y.data(), static_cast<std::streamsize>(y.size()));
        if (left.gcount() != right.gcount() ||
            !std::equal(x.begin(), x.begin() + left.gcount(), y.begin())) {
            return false;
        }
    }
    return left.eof() && right.eof() && !left.bad() && !right.bad();
}

std::error_code move_upgrade_file(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::rename(from, to, ec);
#ifdef _WIN32
    for (int n = 0; ec == std::errc::permission_denied && n < 15; ++n) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        fs::rename(from, to, ec);
    }
#endif
    return ec;
}

struct UpgradeUnit {
    fs::path current, staged, saved;
    bool existing;
    bool moved = false;
    bool placed = false;
};

std::expected<void, Error> install_payload(const fs::path& payload, const fs::path& prefix,
                                           const fs::path& self) {
#ifdef _WIN32
    constexpr auto suffix = ".exe";
#else
    constexpr auto suffix = "";
#endif
    const fs::path tool = std::string(Agni::k_ToolName) + suffix;
    const auto executable = fs::path("bin") / tool;
    if (const auto ok = check_payload(payload, tool); !ok) {
        return ok;
    }
    std::error_code ec;
    const auto exe_installed = installed_entry(prefix, executable, fs::file_type::regular);
    if (!exe_installed) {
        return std::unexpected(exe_installed.error());
    }
    const bool same_exe = fs::equivalent(self, prefix / executable, ec) && !ec;
    if (!prefix.is_absolute() || prefix == prefix.root_path() || !*exe_installed || !same_exe) {
        return make_error("PKG0003", "upgrade requires an installed bin/" + tool.string());
    }
    const auto previous = fs::path("bin") / (std::string("agnic") + suffix);
    const auto has_current_math =
        installed_entry(prefix, "share/agni/stdlib/std/math.agni", fs::file_type::regular);
    if (!has_current_math) {
        return std::unexpected(has_current_math.error());
    }
    const bool current = *has_current_math;
    bool legacy = false;
    if (!current) {
        const auto has_prev = installed_entry(prefix, previous, fs::file_type::regular);
        if (!has_prev) {
            return std::unexpected(has_prev.error());
        }
        const auto has_legacy_math =
            installed_entry(prefix, "stdlib/std/math.agni", fs::file_type::regular);
        if (!has_legacy_math) {
            return std::unexpected(has_legacy_math.error());
        }
        legacy = *has_prev && *has_legacy_math;
    }
    if (!current && !legacy) {
        return make_error("PKG0003", "cannot identify an Agni installation under " + prefix.string());
    }

    const auto recovery = prefix / (".agni-recovery." + std::to_string(next_nonce()));
    std::vector<UpgradeUnit> units;
    if (legacy) {
        // Move former tools outside PATH. Do not remove equivalently named user programs.
        for (const char* name : {"agnic", "fmt-cx", "crux", "cruxc"}) {
            const auto rel = fs::path("bin") / (std::string(name) + suffix);
            const auto path = prefix / rel;
            if (!fs::is_regular_file(fs::symlink_status(path, ec))) {
                continue;
            }
            const auto has_rel = installed_entry(prefix, rel, fs::file_type::regular);
            if (!has_rel) {
                return std::unexpected(has_rel.error());
            }
            if (!*has_rel) {
                continue;
            }
            if ((std::string_view(name) == "crux" && !matching_files(path, self)) ||
                (std::string_view(name) == "cruxc" && !matching_files(path, prefix / previous))) {
                continue;
            }
            units.push_back({path, {}, recovery / "old" / rel, true});
        }
    }
    for (const char* item :
         {"share/agni/stdlib", "share/agni/debug", "share/licenses/agni", "lib/agni/vendor"}) {
        const auto has_item = installed_entry(prefix, item, fs::file_type::directory);
        if (!has_item) {
            return std::unexpected(has_item.error());
        }
        units.push_back({prefix / item, recovery / "new" / item, recovery / "old" / item,
                         *has_item});
    }
    units.push_back(
        {prefix / executable, recovery / "new" / executable, recovery / "old" / executable, true});

    // Stage on the destination volume. No old files move until all copies are complete.
    if (!fs::create_directory(recovery, ec) || ec) {
        return make_error("PKG0003",
                          "cannot reserve upgrade recovery directory " + recovery.string());
    }
    auto rollback = [&](Error original) -> std::unexpected<Error> {
        bool restored = true;
        for (auto it = units.rbegin(); it != units.rend(); ++it) {
            if (it->placed && move_upgrade_file(it->current, it->staged)) {
                restored = false;
                continue;
            }
            if (it->moved && move_upgrade_file(it->saved, it->current)) {
                restored = false;
            }
        }
        if (!restored) {
            return make_error("PKG0003",
                              "incomplete rollback, recover files from " + recovery.string());
        }
        std::error_code rm_ec;
        fs::remove_all(recovery, rm_ec);
        return std::unexpected(std::move(original));
    };

    for (auto& unit : units) {
        if (unit.existing) {
            fs::create_directories(unit.saved.parent_path(), ec);
            if (ec) {
                return rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
        }
        if (unit.staged.empty()) {
            continue;
        }
        fs::create_directories(unit.current.parent_path(), ec);
        if (ec) {
            return rollback(Error("PKG0003", "cannot install release: " + ec.message()));
        }
        fs::create_directories(unit.staged.parent_path(), ec);
        if (ec) {
            return rollback(Error("PKG0003", "cannot install release: " + ec.message()));
        }
        if (&unit == &units.back()) {
            if (const auto ok = copy_file_with_perms(payload / executable, unit.staged); !ok) {
                return rollback(ok.error());
            }
#ifndef _WIN32
            // Preserve the existing access scope and never add special mode bits.
            const auto st = fs::status(self, ec);
            if (ec) {
                return rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
            const auto access = st.permissions() & fs::perms::all;
            fs::permissions(unit.staged, access, fs::perm_options::replace, ec);
            if (ec) {
                return rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
            if (const auto ok = copy_file_with_perms(self, unit.saved); !ok) {
                return rollback(ok.error());
            }
            fs::permissions(unit.saved, access, fs::perm_options::replace, ec);
            if (ec) {
                return rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
#endif
        } else {
            if (const auto ok =
                    copy_dir_recursive(payload / unit.current.lexically_relative(prefix),
                                       unit.staged);
                !ok) {
                return rollback(ok.error());
            }
        }
    }
    for (auto& unit : units) {
        bool save_first = unit.existing;
#ifndef _WIN32
        // The old image was copied above. POSIX can rename over the running file atomically.
        save_first = save_first && &unit != &units.back();
#endif
        if (save_first) {
            if (auto move_ec = move_upgrade_file(unit.current, unit.saved)) {
                return rollback(Error("PKG0003",
                                      "cannot save " + unit.current.string() + ": " +
                                          move_ec.message()));
            }
            unit.moved = true;
        }
        if (!unit.staged.empty()) {
            if (auto move_ec = move_upgrade_file(unit.staged, unit.current)) {
                return rollback(Error("PKG0003",
                                      "cannot install " + unit.current.string() + ": " +
                                          move_ec.message()));
            }
            unit.placed = true;
        }
    }
    // Retain the prior release, including a running Windows executable, outside PATH.
    fs::remove_all(recovery / "new", ec);
    return {};
}

} // namespace

std::expected<UpgradeResult, Error> run_upgrade(const UpgradeOptions& options) {
    const std::string repo =
        options.repo.empty() ? std::string(default_upgrade_repo) : options.repo;
    if (!valid_repo_slug(repo)) {
        return make_error("PKG0001", "invalid --repo value '" + shown(repo) + "' (expected owner/repo)");
    }

    std::string raw_api_url = options.api_url;
    if (raw_api_url.empty()) {
        if (const auto env_api = Agni::TryAgniEnv("UPGRADE_API_URL");
            env_api && *env_api && !(*env_api)->empty()) {
            raw_api_url = **env_api;
        } else {
            raw_api_url = std::string(default_github_api_url);
        }
    }
    const std::string api_url = strip_trailing_slashes(raw_api_url);
    const bool allow_loopback_http =
        api_url.starts_with("http://") && is_loopback_http(api_url.substr(7));
    if (!valid_upgrade_url(api_url, allow_loopback_http)) {
        return make_error("PKG0001", "invalid or insecure --api-url: " + shown(api_url));
    }

    const std::string current_version = normalize_current_version(CRUX_COMPILER_VERSION);
    const auto current_sv = parse_semver(current_version);
    if (!current_sv) {
        return make_error("PKG0002", "cannot parse current compiler version: " + current_version);
    }

    std::string requested_version;
    if (!options.version.empty()) {
        requested_version = strip_leading_v(options.version);
        if (!parse_semver(requested_version)) {
            return make_error("PKG0001", "invalid --version '" + shown(options.version) +
                                             "' (expected e.g. 0.5.0 or v0.5.0)");
        }
    }

    const auto self_exe_res = Agni::TryExecutablePath();
    if (!self_exe_res) {
        return make_error("PKG0002", self_exe_res.error());
    }
    const fs::path& self_exe = *self_exe_res;
    const fs::path exe_dir = self_exe.parent_path();
    const bool has_bin_dir = ascii_lower(exe_dir.filename().string()) == "bin";
    const fs::path install_root = has_bin_dir ? exe_dir.parent_path() : exe_dir;

    auto scratch_res = TempDirGuard::Create(upgrade_scratch_parent(), "upgrade");
    if (!scratch_res) {
        return std::unexpected(scratch_res.error());
    }
    TempDirGuard scratch = std::move(*scratch_res);
    const fs::path hdr_path = scratch.dir / "headers.txt";
    const fs::path json_path = scratch.dir / "release.json";

    const std::vector<std::pair<std::string, std::string>> api_headers = {
        {"Accept", "application/vnd.github+json"},
        {"User-Agent", "agni/" + current_version},
    };

    DownloadResponse rel_resp;
    if (requested_version.empty()) {
        const std::string url = api_url + "/repos/" + repo + "/releases/latest";
        if (options.verbose && !options.quiet && !options.json) {
            std::cerr << "[upgrade] querying " << url << "\n";
        }
        auto resp = http_get_to_file(url, json_path, hdr_path, api_headers, max_api_response_bytes,
                                     allow_loopback_http);
        if (!resp) {
            return std::unexpected(resp.error());
        }
        rel_resp = std::move(*resp);
        if (rel_resp.status != 200) {
            return make_error("PKG0002", "failed to fetch latest release for " + repo + " (HTTP " +
                                             std::to_string(rel_resp.status) +
                                             "): " + body_error_hint(json_path));
        }
    } else {
        const std::string url_v =
            api_url + "/repos/" + repo + "/releases/tags/v" + requested_version;
        if (options.verbose && !options.quiet && !options.json) {
            std::cerr << "[upgrade] querying " << url_v << "\n";
        }
        auto resp = http_get_to_file(url_v, json_path, hdr_path, api_headers,
                                     max_api_response_bytes, allow_loopback_http);
        if (!resp) {
            return std::unexpected(resp.error());
        }
        rel_resp = std::move(*resp);
        if (rel_resp.status == 404) {
            const std::string url_bare =
                api_url + "/repos/" + repo + "/releases/tags/" + requested_version;
            if (options.verbose && !options.quiet && !options.json) {
                std::cerr << "[upgrade] querying " << url_bare << "\n";
            }
            resp = http_get_to_file(url_bare, json_path, hdr_path, api_headers,
                                    max_api_response_bytes, allow_loopback_http);
            if (!resp) {
                return std::unexpected(resp.error());
            }
            rel_resp = std::move(*resp);
        }
        if (rel_resp.status != 200) {
            return make_error("PKG0002", "release " + requested_version + " not found for " + repo +
                                             " (HTTP " + std::to_string(rel_resp.status) +
                                             "): " + body_error_hint(json_path));
        }
    }

    const auto release_body = read_file_bounded(json_path, max_api_response_bytes);
    if (!release_body) {
        return std::unexpected(release_body.error());
    }
    auto rel_outcome = Agni::Protocol::TryParseJson(*release_body);
    if (!rel_outcome.m_Value) {
        return make_error("PKG0007", "malformed JSON in release metadata from " + shown(api_url));
    }
    const auto& rel_json = *rel_outcome.m_Value;
    if (!rel_json.IsObject()) {
        return make_error("PKG0007", "release metadata response is not a JSON object");
    }

    const auto* tag_ptr = rel_json.StringAt("tag_name");
    if (!tag_ptr || tag_ptr->empty()) {
        return make_error("PKG0007", "release metadata is missing tag_name");
    }
    const std::string tag_name = *tag_ptr;
    const std::string target_version = strip_leading_v(tag_name);
    const auto target_sv = parse_semver(target_version);
    if (!target_sv) {
        return make_error("PKG0007", "release tag_name is not valid semver: " + shown(tag_name));
    }

    const std::string slug(platform_slug());
    const std::string ext(platform_archive_ext());
    std::string expected_asset = "agni-" + target_version + "-" + slug + ext;
    const std::string alt_asset = "agni-v" + target_version + "-" + slug + ext;

    UpgradeResult result;
    result.current_version = current_version;
    result.target_version = target_version;
    result.tag_name = tag_name;
    result.repo = repo;
    result.asset_name = expected_asset;
    result.install_root = install_root.string();
    result.check_only = options.check_only;
    result.update_available = (*target_sv > *current_sv);
    result.forced = options.force;

    if (options.check_only) {
        return result;
    }

    const bool same_or_older =
        requested_version.empty() ? (*target_sv <= *current_sv) : (*target_sv == *current_sv);
    if (same_or_older && !options.force) {
        return result;
    }

    const auto* assets = rel_json.Get("assets");
    if (!assets || !assets->IsArray()) {
        return make_error("PKG0007", "release " + tag_name + " contains no assets");
    }

    std::string asset_url;
    std::string alt_asset_url;
    std::string sums_url;
    for (const auto& item : assets->Items()) {
        if (!item.IsObject()) {
            continue;
        }
        const auto* name = item.StringAt("name");
        const auto* dl = item.StringAt("browser_download_url");
        if (!name || !dl) {
            continue;
        }
        if (*name == expected_asset) {
            asset_url = *dl;
        } else if (*name == alt_asset) {
            alt_asset_url = *dl;
        } else if (*name == "SHA256SUMS.txt") {
            sums_url = *dl;
        }
    }
    if (asset_url.empty() && !alt_asset_url.empty()) {
        expected_asset = alt_asset;
        asset_url = alt_asset_url;
        result.asset_name = expected_asset;
    }
    if (asset_url.empty()) {
        return make_error("PKG0007",
                          "release " + tag_name + " does not contain asset '" + expected_asset + "'");
    }
    if (sums_url.empty()) {
        return make_error("PKG0007", "release " + tag_name + " does not contain SHA256SUMS.txt");
    }

    const std::vector<std::pair<std::string, std::string>> dl_headers = {
        {"User-Agent", "agni/" + current_version},
    };

    const fs::path sums_path = scratch.dir / "SHA256SUMS.txt";
    if (options.verbose && !options.quiet && !options.json) {
        std::cerr << "[upgrade] downloading " << sums_url << "\n";
    }
    const auto sums_resp = http_get_to_file(sums_url, sums_path, hdr_path, dl_headers,
                                            max_checksum_file_bytes, allow_loopback_http);
    if (!sums_resp) {
        return std::unexpected(sums_resp.error());
    }
    if (sums_resp->status != 200) {
        return make_error("PKG0002", "failed to download SHA256SUMS.txt (HTTP " +
                                         std::to_string(sums_resp->status) + ")");
    }
    const auto sums_text = read_file_bounded(sums_path, max_checksum_file_bytes);
    if (!sums_text) {
        return std::unexpected(sums_text.error());
    }
    const auto want_sha256 = find_sha256_in_sums(*sums_text, expected_asset);
    if (!want_sha256) {
        return make_error("PKG0007",
                          "SHA256SUMS.txt does not list checksum for '" + expected_asset + "'");
    }

    const fs::path archive_path = scratch.dir / expected_asset;
    if (options.verbose && !options.quiet && !options.json) {
        std::cerr << "[upgrade] downloading " << asset_url << "\n";
    }
    const auto arc_resp = http_get_to_file(asset_url, archive_path, hdr_path, dl_headers,
                                           max_archive_download_bytes, allow_loopback_http);
    if (!arc_resp) {
        return std::unexpected(arc_resp.error());
    }
    if (arc_resp->status != 200) {
        return make_error("PKG0002", "failed to download " + expected_asset + " (HTTP " +
                                         std::to_string(arc_resp->status) + ")");
    }

    const auto archive_bytes = read_file_bounded(archive_path, max_archive_download_bytes);
    if (!archive_bytes) {
        return std::unexpected(archive_bytes.error());
    }
    const std::string got_sha256 = Agni::sha256_hex(*archive_bytes);
    if (got_sha256 != *want_sha256) {
        return make_error("PKG0007", "SHA-256 checksum mismatch for '" + expected_asset +
                                         "': expected " + *want_sha256 + ", got " + got_sha256);
    }

    const fs::path extract_dir = scratch.dir / "extracted";
    if (const auto ok = extract_archive_checked(archive_path, extract_dir); !ok) {
        return std::unexpected(ok.error());
    }
    const auto payload_root = locate_payload_root(extract_dir);
    if (!payload_root) {
        return std::unexpected(payload_root.error());
    }

    if (!has_bin_dir) {
        return make_error("PKG0003", "upgrade requires the installed tool in a bin directory");
    }
    if (const auto ok = install_payload(*payload_root, install_root, self_exe); !ok) {
        return std::unexpected(ok.error());
    }

    result.upgraded = true;
    return result;
}

} // namespace Agni::project
