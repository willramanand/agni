#include "package/registry/TarArchive.hpp"

#include "base/Hash.hpp"
#include "diagnostic_render.hpp"
#include "package/Error.hpp"
#include "package/registry/Common.hpp"
#include "package/registry/GzipCodec.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni::project::registry_internal {
namespace fs = std::filesystem;
namespace {

constexpr size_t max_pax_bytes = 8192;

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

} // namespace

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

std::expected<std::string, Error> validate_archive_relpath(std::string_view raw, bool is_dir) {
    if (raw.empty()) {
        return reg_error("PKG0007", "archive contains empty entry path");
    }
    if (!valid_utf8(raw)) {
        return reg_error("PKG0007", "archive entry path is not valid UTF-8: " + shown(raw));
    }
    if (raw.front() == '/' || raw.starts_with("./")) {
        return reg_error("PKG0007", "archive entry path escapes root: " + shown(raw));
    }
    if (is_dir && raw.back() == '/') {
        raw.remove_suffix(1);
    }
    if (raw.empty() || raw.back() == '/') {
        return reg_error("PKG0007", "archive contains malformed entry path: " + shown(raw));
    }
    if (raw.size() > 1024) {
        return reg_error("PKG0007", "archive entry path exceeds 1024 bytes");
    }
    for (char c : raw) {
        const auto b = static_cast<unsigned char>(c);
        if (b < 0x20 || b == 0x7f || c == '\\' || c == ':' || c == '<' || c == '>' || c == '"' ||
            c == '|' || c == '?' || c == '*') {
            return reg_error("PKG0007",
                             "archive entry path contains forbidden character: " + shown(raw));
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
            return reg_error("PKG0007", "archive entry segment is unsafe: " + shown(raw));
        }
        if (is_windows_reserved_stem(seg)) {
            return reg_error("PKG0007", "archive entry uses Windows reserved name: " + shown(raw));
        }
        const std::string low = ascii_lower(seg);
        if (low == ".git" || low == ".agni" || low == ".crux" || low.starts_with(".env")) {
            return reg_error("PKG0007", "archive contains forbidden metadata path: " + shown(raw));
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

std::expected<uint64_t, Error> parse_tar_octal(const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == 0)) {
        ++i;
    }
    uint64_t val = 0;
    for (; i < n && p[i] != 0 && p[i] != ' '; ++i) {
        if (p[i] < '0' || p[i] > '7') {
            return reg_error("PKG0007", "invalid octal field in tar header");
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

std::expected<void, Error> parse_pax_overrides(const uint8_t* buf, size_t len,
                                               std::optional<std::string>& out_path,
                                               std::optional<uint64_t>& out_size) {
    size_t pos = 0;
    while (pos < len) {
        size_t sp = pos;
        while (sp < len && buf[sp] >= '0' && buf[sp] <= '9') {
            ++sp;
        }
        if (sp == pos || sp >= len || buf[sp] != ' ') {
            return reg_error("PKG0007", "malformed PAX extended header in archive");
        }
        uint64_t rec_len = 0;
        for (size_t k = pos; k < sp; ++k) {
            const uint64_t digit = static_cast<uint64_t>(buf[k] - '0');
            if (rec_len > (max_pax_bytes - digit) / 10) {
                return reg_error("PKG0007", "PAX record length overflow in archive");
            }
            rec_len = rec_len * 10 + digit;
        }
        if (rec_len < static_cast<uint64_t>(sp - pos + 3) ||
            pos + rec_len > static_cast<uint64_t>(len)) {
            return reg_error("PKG0007", "out-of-bounds PAX record length in archive");
        }
        const size_t rec_end = pos + static_cast<size_t>(rec_len);
        if (buf[rec_end - 1] != '\n') {
            return reg_error("PKG0007", "unterminated PAX record in archive");
        }
        const std::string_view kv(reinterpret_cast<const char*>(buf + sp + 1),
                                  rec_end - (sp + 1) - 1);
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos) {
            return reg_error("PKG0007", "malformed PAX key/value record");
        }
        const std::string_view key = kv.substr(0, eq);
        const std::string_view val = kv.substr(eq + 1);
        if (key == "path") {
            out_path = std::string(val);
        } else if (key == "size") {
            uint64_t parsed = 0;
            if (val.empty()) {
                return reg_error("PKG0007", "empty PAX size override");
            }
            for (char c : val) {
                if (c < '0' || c > '9') {
                    return reg_error("PKG0007", "invalid PAX size override");
                }
                const uint64_t digit = static_cast<uint64_t>(c - '0');
                if (parsed > (max_registry_single_file_bytes - digit) / 10) {
                    return reg_error("PKG0007", "PAX size override exceeds maximum file limit");
                }
                parsed = parsed * 10 + digit;
            }
            out_size = parsed;
        }
        pos = rec_end;
    }
    return {};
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

// ---------- Tar Pack / Unpack Helpers ----------

std::expected<void, Error> unpack_tar_gz_verified(const std::vector<uint8_t>& bytes,
                                                  const fs::path& staging_dir) {
    if (bytes.size() > max_registry_archive_bytes) {
        return reg_error("PKG0007", "downloaded registry archive exceeds 10 MiB limit");
    }
    const auto tar_res = gunzip_bounded(bytes, max_registry_unpacked_bytes);
    if (!tar_res) return std::unexpected(tar_res.error());
    const auto& tar = *tar_res;
    if (tar.size() % 512 != 0) {
        return reg_error("PKG0007", "corrupt tar stream: size is not a multiple of 512 bytes");
    }

    std::error_code ec;
    fs::create_directories(staging_dir, ec);
    if (ec) {
        return reg_error("PKG0002",
                         "cannot create registry staging directory " + staging_dir.string());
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
                    return reg_error("PKG0007", "trailing non-zero data after tar EOF marker");
                }
            }
            saw_eof = true;
            break;
        }

        const auto want_sum = parse_tar_octal(hdr + 148, 8);
        if (!want_sum) return std::unexpected(want_sum.error());
        uint64_t got_sum = 0;
        for (size_t i = 0; i < 512; ++i) {
            got_sum += (i >= 148 && i < 156) ? static_cast<uint64_t>(' ') : hdr[i];
        }
        if (*want_sum != got_sum) {
            return reg_error("PKG0007", "tar header checksum mismatch");
        }

        const uint8_t typeflag = hdr[156];
        const auto size_res = parse_tar_octal(hdr + 124, 12);
        if (!size_res) return std::unexpected(size_res.error());
        uint64_t size = *size_res;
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
                return reg_error("PKG0007", "oversized or truncated PAX header in archive");
            }
            if (auto ok = parse_pax_overrides(tar.data() + offset, static_cast<size_t>(size),
                                              pax_path, pax_size);
                !ok) {
                return ok;
            }
            offset += static_cast<size_t>(((size + 511) / 512) * 512);
            continue;
        }
        if (typeflag == 'g') {
            return reg_error("PKG0007", "global PAX headers are forbidden in registry archives");
        }
        if (typeflag != '0' && typeflag != '\0' && typeflag != '5') {
            return reg_error("PKG0007", "archive contains forbidden non-regular entry type");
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
            return reg_error("PKG0007", "archive exceeds maximum of 4096 entries");
        }
        if (size > max_registry_single_file_bytes || (is_dir && size != 0)) {
            return reg_error("PKG0007",
                             "archive file exceeds 16 MiB limit or directory has non-zero size");
        }
        if (total_file_bytes + size > max_registry_unpacked_bytes) {
            return reg_error("PKG0007", "archive total extracted bytes exceed 64 MiB limit");
        }
        const size_t padded = static_cast<size_t>(((size + 511) / 512) * 512);
        if (offset + padded > tar.size()) {
            return reg_error("PKG0007", "truncated tar entry payload in archive");
        }

        const auto rel_res = validate_archive_relpath(raw_name, is_dir);
        if (!rel_res) return std::unexpected(rel_res.error());
        const auto& rel = *rel_res;
        const std::string low_rel = ascii_lower(rel);
        if (!seen_lower_paths.insert(low_rel).second) {
            return reg_error("PKG0007", "archive contains case-colliding path: " + shown(rel));
        }

        // Track and validate all parent directory prefixes so files never collide with dirs
        // and different case variants of an implicit/explicit parent directory cannot coexist.
        for (size_t slash = rel.find('/'); slash != std::string::npos;
             slash = rel.find('/', slash + 1)) {
            const std::string pref = rel.substr(0, slash);
            const std::string low_pref = ascii_lower(pref);
            if (file_paths.contains(low_pref)) {
                return reg_error("PKG0007",
                                 "archive entry path traverses through regular file: " + shown(rel));
            }
            const auto [it, inserted] = canonical_dirs.emplace(low_pref, pref);
            if (!inserted && it->second != pref) {
                return reg_error("PKG0007",
                                 "archive contains case-colliding directory: " + shown(rel));
            }
        }

        const fs::path dst = staging_dir / fs::path(rel);
        if (is_dir) {
            if (file_paths.contains(low_rel)) {
                return reg_error("PKG0007",
                                 "archive entry collides with regular file: " + shown(rel));
            }
            const auto [it, inserted] = canonical_dirs.emplace(low_rel, rel);
            if (!inserted && it->second != rel) {
                return reg_error("PKG0007",
                                 "archive contains case-colliding directory: " + shown(rel));
            }
            fs::create_directories(dst, ec);
            if (ec) {
                return reg_error("PKG0002",
                                 "cannot create directory in staging cache: " + shown(rel));
            }
        } else {
            if (canonical_dirs.contains(low_rel)) {
                return reg_error("PKG0007", "archive entry collides with directory: " + shown(rel));
            }
            file_paths.insert(low_rel);
            total_file_bytes += static_cast<size_t>(size);
            fs::create_directories(dst.parent_path(), ec);
            if (ec) {
                return reg_error("PKG0002",
                                 "cannot create parent directory in staging cache: " + shown(rel));
            }
            std::ofstream out(dst, std::ios::binary | std::ios::trunc);
            if (!out) {
                return reg_error("PKG0002", "cannot write extracted file: " + shown(rel));
            }
            if (size > 0) {
                out.write(reinterpret_cast<const char*>(tar.data() + offset),
                          static_cast<std::streamsize>(size));
            }
            out.close();
            if (!out) {
                return reg_error("PKG0002", "failed writing extracted file: " + shown(rel));
            }
        }
        offset += padded;
    }
    if (!saw_eof) {
        return reg_error("PKG0007", "truncated tar stream missing EOF marker");
    }
    return {};
}

std::expected<PackedArchive, Error> pack_tar_gz_deterministic(const fs::path& package_root) {
    std::error_code ec;
    const fs::path canonical_root = fs::canonical(package_root, ec);
    if (ec) {
        return reg_error("PKG0002", "cannot resolve package directory " + package_root.string());
    }
    const auto rules = load_gitignore(canonical_root);

    std::vector<std::pair<std::string, fs::path>> files;
    std::set<std::string> lower_paths;

    for (auto it = fs::recursive_directory_iterator(canonical_root, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec) {
            return reg_error("PKG0002", "cannot inspect package tree while packing");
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
            return reg_error("PKG0001", "cannot publish package containing symlink: " + shown(rel));
        }
        if (!is_dir && !fs::is_regular_file(status)) {
            return reg_error("PKG0001", "cannot publish special file: " + shown(rel));
        }
        if (fs::is_regular_file(status)) {
            const auto clean = validate_archive_relpath(rel, false);
            if (!clean) return std::unexpected(clean.error());
            if (!lower_paths.insert(ascii_lower(*clean)).second) {
                return reg_error("PKG0001",
                                 "package contains case-colliding file paths: " + shown(*clean));
            }
            files.emplace_back(*clean, it->path());
        }
    }
    if (ec) {
        return reg_error("PKG0002", "cannot walk package directory " + canonical_root.string());
    }
    if (files.size() > max_registry_entries) {
        return reg_error("PKG0001", "package exceeds maximum of 4096 packed files");
    }
    std::sort(files.begin(), files.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    PackedArchive packed;
    std::vector<uint8_t> tar;
    Hasher tree_hasher;
    tree_hasher.Update("crux-git-tree-1\n");

    for (const auto& [rel, full_path] : files) {
        const auto sz = fs::file_size(full_path, ec);
        if (ec || sz > max_registry_single_file_bytes) {
            return reg_error("PKG0001",
                             "packed file exceeds 16 MiB limit or cannot be sized: " + shown(rel));
        }
        if (packed.uncompressed_bytes + static_cast<size_t>(sz) > max_registry_unpacked_bytes) {
            return reg_error("PKG0001", "packed package exceeds 64 MiB uncompressed limit");
        }
        std::vector<uint8_t> data(static_cast<size_t>(sz));
        std::ifstream in(full_path, std::ios::binary);
        if (!in) {
            return reg_error("PKG0002", "cannot read file for packing: " + shown(rel));
        }
        if (sz > 0) {
            in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(sz));
            if (!in) {
                return reg_error("PKG0002", "failed reading file for packing: " + shown(rel));
            }
        }
        packed.uncompressed_bytes += data.size();
        packed.files.push_back(rel);

        tree_hasher.Update(rel).Update("\0", 1).Update(std::to_string(data.size())).Update("\0", 1);
        if (!data.empty()) {
            tree_hasher.Update(data.data(), data.size());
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

    packed.tree_blake3 = tree_hasher.GetHexDigest();
    packed.bytes = gzip_stored_deterministic(tar);
    if (packed.bytes.size() > max_registry_archive_bytes) {
        return reg_error("PKG0001", "compressed package archive exceeds 10 MiB limit");
    }
    packed.archive_sha256 = Agni::sha256_hex(
        std::string_view(reinterpret_cast<const char*>(packed.bytes.data()), packed.bytes.size()));
    return packed;
}

} // namespace Agni::project::registry_internal
