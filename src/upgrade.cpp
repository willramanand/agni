#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "config.hpp"
#include "crux.hpp"
#include "diagnostic_render.hpp"
#include "git_source.hpp"
#include "lsp_json.hpp"
#include "project.hpp"
#include "upgrade.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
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

namespace crux::project {
namespace {

constexpr std::string_view default_upgrade_repo = "willramanand/agni";
constexpr std::string_view default_github_api_url = "https://api.github.com";
constexpr size_t max_upgrade_url_bytes = 2048;
constexpr size_t max_api_response_bytes = size_t{4} * 1024 * 1024;
constexpr size_t max_checksum_file_bytes = size_t{1} * 1024 * 1024;
constexpr size_t max_archive_download_bytes = size_t{512} * 1024 * 1024;
constexpr size_t max_archive_entries = 32768;
constexpr unsigned upgrade_http_timeout_ms = 300 * 1000;

[[noreturn]] void fail(const std::string& code, const std::string& message) {
    throw Error(code, message);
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
    try {
        return git_cache_root().parent_path() / "upgrade-tmp";
    } catch (...) {
        std::error_code ec;
        auto sys_tmp = fs::temp_directory_path(ec);
        if (!ec && !sys_tmp.empty()) {
            return sys_tmp / "agni-upgrade-tmp";
        }
        return fs::current_path() / ".agni-upgrade-tmp";
    }
}

struct TempDirGuard {
    fs::path dir;
    explicit TempDirGuard(const fs::path& parent, std::string_view tag) {
        std::error_code ec;
        fs::create_directories(parent, ec);
        for (int attempt = 0; attempt < 32; ++attempt) {
            fs::path cand = parent / (std::string(tag) + "-" + std::to_string(next_nonce()));
            if (fs::create_directory(cand, ec) && !ec) {
                dir = std::move(cand);
                return;
            }
        }
        fail("PKG0002", "cannot allocate temporary directory under " + parent.string());
    }
    ~TempDirGuard() {
        try {
            if (!dir.empty()) {
                std::error_code ec;
                fs::remove_all(dir, ec);
            }
        } catch (...) {
            return;
        }
    }
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
};

std::string find_program(const char* agni_env_suffix, const char* exe_name,
                         const char* win_sys32_name, const char* missing_msg) {
    if (const auto chosen = abs_agni_env_path(agni_env_suffix)) {
        return chosen->string();
    }
#ifdef _WIN32
    constexpr char sep = ';';
#else
    constexpr char sep = ':';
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
    fail("PKG0002", missing_msg);
}

std::string find_curl_program() {
#ifdef _WIN32
    return find_program("CURL", "curl.exe", "curl.exe",
                        "upgrade requires `curl` on PATH (or an absolute AGNI_CURL)");
#else
    return find_program("CURL", "curl", nullptr,
                        "upgrade requires `curl` on PATH (or an absolute AGNI_CURL)");
#endif
}

std::string find_tar_program() {
#ifdef _WIN32
    return find_program("TAR", "tar.exe", "tar.exe",
                        "upgrade requires `tar` on PATH (or an absolute AGNI_TAR)");
#else
    return find_program("TAR", "tar", nullptr,
                        "upgrade requires `tar` on PATH (or an absolute AGNI_TAR)");
#endif
}

std::string escape_curl_cfg(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 4);
    out.push_back('"');
    for (char c : value) {
        const auto b = static_cast<unsigned char>(c);
        if (b < 0x20 || b == 0x7f) {
            fail("PKG0001", "upgrade URL/header contains illegal control characters");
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

DownloadResponse http_get_to_file(const std::string& url, const fs::path& out_path,
                                  const fs::path& hdr_path,
                                  const std::vector<std::pair<std::string, std::string>>& headers,
                                  size_t max_bytes, bool allow_loopback_http) {
    if (!valid_upgrade_url(url, allow_loopback_http)) {
        fail("PKG0001", "invalid or insecure upgrade URL: " + shown(url));
    }
    const std::string curl_exe = find_curl_program();

    std::string cfg;
    cfg += "url = " + escape_curl_cfg(url) + "\n";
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

    static const std::vector<std::string> strip_env = {"AGNI_REGISTRY_TOKEN",
                                                       "CRUX_REGISTRY_TOKEN"};
    const auto res = capture_process({curl_exe, "--config", "-"}, size_t{64} * 1024, false,
                                     upgrade_http_timeout_ms, &cfg, &strip_env);
    if (res.exit_code != 0) {
        fail("PKG0002", "HTTP request failed for " + shown(url) + ": " + shown(res.err));
    }

    DownloadResponse resp;
    resp.file_path = out_path;
    const std::string code_str = trim_copy(res.out);
    if (!code_str.empty()) {
        try {
            resp.status = std::stoi(code_str);
        } catch (...) {
            resp.status = 0;
        }
    }
    std::error_code ec;
    if (fs::is_regular_file(out_path, ec)) {
        const auto sz = fs::file_size(out_path, ec);
        if (ec || sz > max_bytes) {
            fail("PKG0007", "downloaded response exceeds size limit for " + shown(url));
        }
    }
    return resp;
}

std::string read_file_bounded(const fs::path& path, size_t max_bytes) {
    std::error_code ec;
    const auto sz = fs::file_size(path, ec);
    if (ec || sz > max_bytes) {
        fail("PKG0007", "file exceeds size limit or cannot be read: " + path.string());
    }
    std::string out(static_cast<size_t>(sz), '\0');
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        fail("PKG0002", "cannot open file: " + path.string());
    }
    if (sz > 0) {
        in.read(out.data(), static_cast<std::streamsize>(sz));
        if (!in) {
            fail("PKG0002", "cannot read file: " + path.string());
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
    } catch (const std::exception&) {
        return shown(text);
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

void validate_archive_entry_path(std::string_view raw) {
    std::string_view s = raw;
    if (!s.empty() && s.back() == '\r') {
        s.remove_suffix(1);
    }
    if (s.empty()) {
        return;
    }
    while (s.ends_with('/')) {
        s.remove_suffix(1);
    }
    if (s.empty() || s == ".") {
        return;
    }
    if (s.starts_with("./")) {
        s.remove_prefix(2);
    }
    if (s.empty()) {
        return;
    }
    if (s.front() == '/' || s.front() == '\\') {
        fail("PKG0007", "archive entry path escapes root: " + shown(raw));
    }
    if (s.find('\\') != std::string_view::npos || s.find(':') != std::string_view::npos) {
        fail("PKG0007", "archive entry path contains forbidden characters: " + shown(raw));
    }
    for (size_t start = 0; start <= s.size();) {
        size_t end = s.find('/', start);
        if (end == std::string_view::npos) {
            end = s.size();
        }
        const std::string_view seg = s.substr(start, end - start);
        if (seg == "..") {
            fail("PKG0007", "archive entry path contains '..': " + shown(raw));
        }
        if (end == s.size()) {
            break;
        }
        start = end + 1;
    }
}

void extract_archive_checked(const fs::path& archive_path, const fs::path& extract_dir) {
    const std::string tar_exe = find_tar_program();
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
    const auto list_res = capture_process({tar_exe, list_flag, archive_path.string()},
                                          size_t{8} * 1024 * 1024, false, upgrade_http_timeout_ms);
    if (list_res.exit_code != 0) {
        fail("PKG0007", "cannot inspect release archive: " + shown(list_res.err));
    }
    size_t entry_count = 0;
    {
        std::istringstream iss(list_res.out);
        std::string line;
        while (std::getline(iss, line)) {
            if (++entry_count > max_archive_entries) {
                fail("PKG0007", "release archive exceeds maximum entry count");
            }
            validate_archive_entry_path(line);
        }
    }

    // 2. Reject symlinks / hardlinks / special files before extracting.
    const auto vlist_res =
        capture_process({tar_exe, verbose_flag, archive_path.string()}, size_t{16} * 1024 * 1024,
                        false, upgrade_http_timeout_ms);
    if (vlist_res.exit_code != 0) {
        fail("PKG0007", "cannot inspect release archive metadata: " + shown(vlist_res.err));
    }
    {
        std::istringstream iss(vlist_res.out);
        std::string line;
        while (std::getline(iss, line)) {
            if (line.empty() || line == "\r") {
                continue;
            }
            if (line.front() != '-' && line.front() != 'd') {
                fail("PKG0007", "release archive contains unsupported non-file entry");
            }
        }
    }

    // 3. Extract into isolated temporary directory.
    std::error_code ec;
    fs::create_directories(extract_dir, ec);
    if (ec) {
        fail("PKG0002", "cannot create extraction directory " + extract_dir.string());
    }
    const auto ext_res =
        capture_process({tar_exe, extract_flag, archive_path.string(), "-C", extract_dir.string()},
                        size_t{1024} * 1024, false, upgrade_http_timeout_ms);
    if (ext_res.exit_code != 0) {
        fail("PKG0007", "failed to extract release archive: " + shown(ext_res.err));
    }

    // 4. Verify no symlinks landed in extract_dir.
    for (fs::recursive_directory_iterator
             it(extract_dir, fs::directory_options::skip_permission_denied, ec),
         end;
         it != end; it.increment(ec)) {
        if (ec) {
            fail("PKG0007", "failed to scan extracted archive tree");
        }
        const auto st = fs::symlink_status(it->path(), ec);
        if (ec || st.type() == fs::file_type::symlink) {
            fail("PKG0007", "extracted archive contains forbidden symbolic link");
        }
    }
}

fs::path locate_payload_root(const fs::path& extract_dir) {
    std::error_code ec;
    if (fs::is_directory(extract_dir / "bin", ec)) {
        return extract_dir;
    }
    std::vector<fs::path> dirs;
    size_t files = 0;
    for (const auto& entry : fs::directory_iterator(extract_dir, ec)) {
        if (entry.is_directory(ec)) {
            dirs.push_back(entry.path());
        } else {
            ++files;
        }
    }
    if (files == 0 && dirs.size() == 1 && fs::is_directory(dirs[0] / "bin", ec)) {
        return dirs[0];
    }
    fail("PKG0007", "release archive does not contain expected bin/ directory");
}

void copy_file_with_perms(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        fail("PKG0003", "cannot stage file " + dst.string() + ": " + ec.message());
    }
#ifndef _WIN32
    const auto st = fs::status(src, ec);
    if (!ec) {
        fs::permissions(dst, st.permissions(), fs::perm_options::replace, ec);
    }
#endif
}

void replace_file_atomic(const fs::path& staged_src, const fs::path& dst, const fs::path& self_exe,
                         bool ensure_exec_perm) {
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    if (ec) {
        fail("PKG0003", "cannot create directory for " + dst.string());
    }

    fs::path tmp = dst;
    tmp += ".new-" + std::to_string(next_nonce());
    copy_file_with_perms(staged_src, tmp);
#ifndef _WIN32
    if (ensure_exec_perm) {
        const auto st = fs::status(tmp, ec);
        if (!ec) {
            fs::permissions(tmp,
                            st.permissions() | fs::perms::owner_exec | fs::perms::group_exec |
                                fs::perms::others_exec,
                            fs::perm_options::replace, ec);
        }
    }
#else
    (void)ensure_exec_perm;
#endif

#ifdef _WIN32
    const bool dst_exists = fs::exists(dst, ec);
    bool is_self = false;
    if (dst_exists) {
        is_self = fs::equivalent(dst, self_exe, ec);
        ec.clear();
    }

    auto try_rename = [](const fs::path& from, const fs::path& to, std::error_code& out_ec) {
        out_ec.clear();
        fs::rename(from, to, out_ec);
        for (int attempt = 0; out_ec == std::errc::permission_denied && attempt < 15; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            out_ec.clear();
            fs::rename(from, to, out_ec);
        }
        return !out_ec;
    };

    if (!is_self) {
        if (try_rename(tmp, dst, ec)) {
            return;
        }
    }

    // Running executable (or locked binary): move existing dst -> dst.old, then move tmp -> dst.
    if (dst_exists) {
        fs::path old_path = dst;
        old_path += ".old";
        std::error_code rm_ec;
        fs::remove(old_path, rm_ec);
        if (fs::exists(old_path, rm_ec)) {
            old_path = dst;
            old_path += ".old." + std::to_string(next_nonce());
        }
        if (!try_rename(dst, old_path, ec)) {
            fs::remove(tmp, rm_ec);
            fail("PKG0003",
                 "cannot move existing binary " + dst.string() + " aside: " + ec.message());
        }
        if (!try_rename(tmp, dst, ec)) {
            // Roll back the old binary if placing the new binary failed.
            std::error_code rb_ec;
            fs::rename(old_path, dst, rb_ec);
            fs::remove(tmp, rm_ec);
            fail("PKG0003", "cannot install new binary " + dst.string() + ": " + ec.message());
        }
        if (!is_self) {
            // Best-effort immediate cleanup for non-running files; running exe .old is cleaned on
            // next startup.
            fs::remove(old_path, rm_ec);
        }
        return;
    }

    if (!try_rename(tmp, dst, ec)) {
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        fail("PKG0003", "cannot install new binary " + dst.string() + ": " + ec.message());
    }
#else
    (void)self_exe;
    fs::rename(tmp, dst, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        fail("PKG0003", "cannot replace " + dst.string() + ": " + ec.message());
    }
#endif
}

void copy_dir_recursive(const fs::path& src_dir, const fs::path& dst_dir) {
    std::error_code ec;
    fs::create_directories(dst_dir, ec);
    if (ec) {
        fail("PKG0003", "cannot create directory " + dst_dir.string() + ": " + ec.message());
    }
    for (fs::recursive_directory_iterator it(src_dir, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            fail("PKG0003", "cannot traverse staged directory " + src_dir.string());
        }
        const auto rel = it->path().lexically_relative(src_dir);
        const fs::path target = dst_dir / rel;
        const auto st = fs::symlink_status(it->path(), ec);
        if (ec || st.type() == fs::file_type::symlink) {
            fail("PKG0007", "refusing symbolic link in upgrade payload: " + rel.string());
        }
        if (st.type() == fs::file_type::directory) {
            fs::create_directories(target, ec);
            if (ec) {
                fail("PKG0003", "cannot create directory " + target.string());
            }
        } else if (st.type() == fs::file_type::regular) {
            fs::create_directories(target.parent_path(), ec);
            if (ec) {
                fail("PKG0003", "cannot create parent directory for " + target.string());
            }
            copy_file_with_perms(it->path(), target);
        }
    }
}

void replace_dir_atomic(const fs::path& src_dir, const fs::path& dst_dir) {
    std::error_code ec;
    if (!fs::is_directory(src_dir, ec)) {
        return;
    }
    const auto nonce = std::to_string(next_nonce());
    fs::path staged_dir = dst_dir;
    staged_dir += ".new-" + nonce;
    fs::path backup_dir = dst_dir;
    backup_dir += ".old-" + nonce;

    auto cleanup_staged = [&]() {
        std::error_code rm_ec;
        fs::remove_all(staged_dir, rm_ec);
    };

    try {
        copy_dir_recursive(src_dir, staged_dir);
    } catch (...) {
        cleanup_staged();
        throw;
    }

    const auto dst_status = fs::symlink_status(dst_dir, ec);
    const bool had_existing = !ec && dst_status.type() != fs::file_type::not_found;
    if (had_existing) {
        if (dst_status.type() != fs::file_type::directory) {
            cleanup_staged();
            fail("PKG0003", "existing install path is not a directory: " + dst_dir.string());
        }
        fs::rename(dst_dir, backup_dir, ec);
#ifdef _WIN32
        for (int attempt = 0; ec == std::errc::permission_denied && attempt < 15; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            ec.clear();
            fs::rename(dst_dir, backup_dir, ec);
        }
#endif
        if (ec) {
            cleanup_staged();
            fail("PKG0003",
                 "cannot move existing directory " + dst_dir.string() + ": " + ec.message());
        }
    }

    fs::rename(staged_dir, dst_dir, ec);
    if (ec) {
        if (had_existing) {
            std::error_code rb_ec;
            fs::rename(backup_dir, dst_dir, rb_ec);
        }
        cleanup_staged();
        fail("PKG0003", "cannot install directory " + dst_dir.string() + ": " + ec.message());
    }

    if (had_existing) {
        std::error_code rm_ec;
        fs::remove_all(backup_dir, rm_ec);
    }
}

void remove_stale_old_files_in(const fs::path& dir) noexcept {
    try {
        std::error_code ec;
        if (dir.empty() || !fs::is_directory(dir, ec)) {
            return;
        }
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (ec) {
                break;
            }
            const std::string name = entry.path().filename().string();
            const bool is_old_file =
                name.ends_with(".old") || name.find(".old.") != std::string::npos;
            if (!is_old_file) {
                continue;
            }
            const auto st = fs::symlink_status(entry.path(), ec);
            if (!ec && st.type() == fs::file_type::regular) {
                fs::remove(entry.path(), ec);
            }
        }
    } catch (...) {
        return;
    }
}

} // namespace

void cleanup_stale_upgrade_files() noexcept {
    try {
        const fs::path self_exe = crux::executable_path();
        remove_stale_old_files_in(self_exe.parent_path());
    } catch (...) {
        return;
    }
}

UpgradeResult run_upgrade(const UpgradeOptions& options) {
    cleanup_stale_upgrade_files();

    const std::string repo =
        options.repo.empty() ? std::string(default_upgrade_repo) : options.repo;
    if (!valid_repo_slug(repo)) {
        fail("PKG0001", "invalid --repo value '" + shown(repo) + "' (expected owner/repo)");
    }

    std::string raw_api_url = options.api_url;
    if (raw_api_url.empty()) {
        if (const auto env_api = crux::agni_env("UPGRADE_API_URL"); env_api && !env_api->empty()) {
            raw_api_url = *env_api;
        } else {
            raw_api_url = std::string(default_github_api_url);
        }
    }
    const std::string api_url = strip_trailing_slashes(raw_api_url);
    const bool allow_loopback_http =
        api_url.starts_with("http://") && is_loopback_http(api_url.substr(7));
    if (!valid_upgrade_url(api_url, allow_loopback_http)) {
        fail("PKG0001", "invalid or insecure --api-url: " + shown(api_url));
    }

    const std::string current_version = normalize_current_version(CRUX_COMPILER_VERSION);
    const auto current_sv = parse_semver(current_version);
    if (!current_sv) {
        fail("PKG0002", "cannot parse current compiler version: " + current_version);
    }

    std::string requested_version;
    if (!options.version.empty()) {
        requested_version = strip_leading_v(options.version);
        if (!parse_semver(requested_version)) {
            fail("PKG0001", "invalid --version '" + shown(options.version) +
                                "' (expected e.g. 0.5.0 or v0.5.0)");
        }
    }

    const fs::path self_exe = crux::executable_path();
    const fs::path exe_dir = self_exe.parent_path();
    const bool has_bin_dir = ascii_lower(exe_dir.filename().string()) == "bin";
    const fs::path& bin_dir = exe_dir;
    const fs::path install_root = has_bin_dir ? exe_dir.parent_path() : exe_dir;

    TempDirGuard scratch(upgrade_scratch_parent(), "upgrade");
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
        rel_resp = http_get_to_file(url, json_path, hdr_path, api_headers, max_api_response_bytes,
                                    allow_loopback_http);
        if (rel_resp.status != 200) {
            fail("PKG0002", "failed to fetch latest release for " + repo + " (HTTP " +
                                std::to_string(rel_resp.status) +
                                "): " + body_error_hint(json_path));
        }
    } else {
        const std::string url_v =
            api_url + "/repos/" + repo + "/releases/tags/v" + requested_version;
        if (options.verbose && !options.quiet && !options.json) {
            std::cerr << "[upgrade] querying " << url_v << "\n";
        }
        rel_resp = http_get_to_file(url_v, json_path, hdr_path, api_headers, max_api_response_bytes,
                                    allow_loopback_http);
        if (rel_resp.status == 404) {
            const std::string url_bare =
                api_url + "/repos/" + repo + "/releases/tags/" + requested_version;
            if (options.verbose && !options.quiet && !options.json) {
                std::cerr << "[upgrade] querying " << url_bare << "\n";
            }
            rel_resp = http_get_to_file(url_bare, json_path, hdr_path, api_headers,
                                        max_api_response_bytes, allow_loopback_http);
        }
        if (rel_resp.status != 200) {
            fail("PKG0002", "release " + requested_version + " not found for " + repo + " (HTTP " +
                                std::to_string(rel_resp.status) +
                                "): " + body_error_hint(json_path));
        }
    }

    const std::string release_body = read_file_bounded(json_path, max_api_response_bytes);
    crux::lsp::Json rel_json;
    try {
        rel_json = crux::lsp::parse_json(release_body);
    } catch (...) {
        fail("PKG0007", "malformed JSON in release metadata from " + shown(api_url));
    }
    if (!rel_json.is_object()) {
        fail("PKG0007", "release metadata response is not a JSON object");
    }

    const auto* tag_ptr = rel_json.string_at("tag_name");
    if (!tag_ptr || tag_ptr->empty()) {
        fail("PKG0007", "release metadata is missing tag_name");
    }
    const std::string tag_name = *tag_ptr;
    const std::string target_version = strip_leading_v(tag_name);
    const auto target_sv = parse_semver(target_version);
    if (!target_sv) {
        fail("PKG0007", "release tag_name is not valid semver: " + shown(tag_name));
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

    const auto* assets = rel_json.get("assets");
    if (!assets || !assets->is_array()) {
        fail("PKG0007", "release " + tag_name + " contains no assets");
    }

    std::string asset_url;
    std::string alt_asset_url;
    std::string sums_url;
    for (const auto& item : assets->items()) {
        if (!item.is_object()) {
            continue;
        }
        const auto* name = item.string_at("name");
        const auto* dl = item.string_at("browser_download_url");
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
        fail("PKG0007", "release " + tag_name + " does not contain asset '" + expected_asset + "'");
    }
    if (sums_url.empty()) {
        fail("PKG0007", "release " + tag_name + " does not contain SHA256SUMS.txt");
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
    if (sums_resp.status != 200) {
        fail("PKG0002",
             "failed to download SHA256SUMS.txt (HTTP " + std::to_string(sums_resp.status) + ")");
    }
    const std::string sums_text = read_file_bounded(sums_path, max_checksum_file_bytes);
    const auto want_sha256 = find_sha256_in_sums(sums_text, expected_asset);
    if (!want_sha256) {
        fail("PKG0007", "SHA256SUMS.txt does not list checksum for '" + expected_asset + "'");
    }

    const fs::path archive_path = scratch.dir / expected_asset;
    if (options.verbose && !options.quiet && !options.json) {
        std::cerr << "[upgrade] downloading " << asset_url << "\n";
    }
    const auto arc_resp = http_get_to_file(asset_url, archive_path, hdr_path, dl_headers,
                                           max_archive_download_bytes, allow_loopback_http);
    if (arc_resp.status != 200) {
        fail("PKG0002", "failed to download " + expected_asset + " (HTTP " +
                            std::to_string(arc_resp.status) + ")");
    }

    const std::string archive_bytes = read_file_bounded(archive_path, max_archive_download_bytes);
    const std::string got_sha256 = crux::sha256_hex(archive_bytes);
    if (got_sha256 != *want_sha256) {
        fail("PKG0007", "SHA-256 checksum mismatch for '" + expected_asset + "': expected " +
                            *want_sha256 + ", got " + got_sha256);
    }

    const fs::path extract_dir = scratch.dir / "extracted";
    extract_archive_checked(archive_path, extract_dir);
    const fs::path payload_root = locate_payload_root(extract_dir);

    const fs::path payload_bin = payload_root / "bin";
    std::vector<fs::path> bin_files;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(payload_bin, ec)) {
        if (ec) {
            fail("PKG0007", "cannot list extracted bin directory");
        }
        const auto st = fs::symlink_status(entry.path(), ec);
        if (!ec && st.type() == fs::file_type::regular) {
            bin_files.push_back(entry.path());
        }
    }
    std::sort(bin_files.begin(), bin_files.end());
    if (bin_files.empty()) {
        fail("PKG0007", "release archive bin/ directory is empty");
    }

    // Update non-binary sibling directories first (stdlib/, lib/, share/).
    for (const char* dir_name : {"stdlib", "lib", "share"}) {
        const fs::path src_sub = payload_root / dir_name;
        if (fs::is_directory(src_sub, ec)) {
            replace_dir_atomic(src_sub, install_root / dir_name);
        }
    }

    // Atomically replace binaries in bin_dir (renaming running agni.exe -> agni.exe.old on
    // Windows).
    for (const auto& src_bin : bin_files) {
        const fs::path dst_bin = bin_dir / src_bin.filename();
        replace_file_atomic(src_bin, dst_bin, self_exe, true);
    }

    result.upgraded = true;
    return result;
}

} // namespace crux::project
