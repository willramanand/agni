#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "registry_source.hpp"

#include "diagnostic_render.hpp"
#include "package/error.h"
#include "protocol/Json.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace crux::project {
namespace fs = std::filesystem;
namespace {

using registry_internal::body_error_hint;
using registry_internal::http_request;
using registry_internal::is_lower_hex64;
using registry_internal::json_text_view;
using registry_internal::reg_error;
using registry_internal::registry_dir_id;
using registry_internal::shown;
using registry_internal::TempDirGuard;
using registry_internal::trim_copy;

// ---------- Sparse Index JSON Parsing ----------

std::expected<std::vector<RegistryIndexVersion>, Error> parse_sparse_ndjson(
    std::string_view raw, std::string_view expected_pkg) {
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
        auto obj_outcome = Agni::Protocol::TryParseJson(line);
        if (!obj_outcome.m_Value) {
            return reg_error("PKG0007",
                             "invalid JSON in registry sparse index for " + shown(expected_pkg));
        }
        const auto& obj = *obj_outcome.m_Value;
        if (!obj.IsObject()) {
            return reg_error("PKG0007", "sparse index line is not a JSON object");
        }
        RegistryIndexVersion ver;
        const auto* name = obj.StringAt("name");
        const auto* vers = obj.StringAt("vers");
        const auto* cksum = obj.StringAt("cksum");
        const auto* tree = obj.StringAt("tree_blake3");
        if (!name || !vers || !cksum || !tree || *name != expected_pkg || !parse_semver(*vers) ||
            !is_lower_hex64(*cksum) || !is_lower_hex64(*tree)) {
            return reg_error("PKG0007",
                             "corrupt sparse index metadata entry for " + shown(expected_pkg));
        }
        ver.name = *name;
        ver.vers = *vers;
        ver.cksum = *cksum;
        ver.tree_blake3 = *tree;
        if (const auto* yanked = obj.Get("yanked"); yanked && yanked->IsBoolean()) {
            ver.yanked = yanked->AsBoolean();
        }
        if (const auto* deps = obj.Get("deps"); deps && deps->IsArray()) {
            for (const auto& d : deps->Items()) {
                if (!d.IsObject()) {
                    return reg_error("PKG0007", "invalid dependency record in sparse index");
                }
                RegistryIndexDep dep;
                const auto* dn = d.StringAt("name");
                const auto* dr = d.StringAt("req");
                if (!dn || !dr) {
                    return reg_error("PKG0007", "missing dependency name/req in sparse index");
                }
                dep.name = *dn;
                if (const auto* pkg = d.StringAt("package"); pkg && !pkg->empty()) {
                    dep.package = *pkg;
                } else {
                    dep.package = dep.name;
                }
                dep.req = *dr;
                if (const auto* reg = d.StringAt("registry"); reg && !reg->empty()) {
                    dep.registry = *reg;
                }
                if (const auto* df = d.Get("default_features"); df && df->IsBoolean()) {
                    dep.default_features = df->AsBoolean();
                }
                if (const auto* feats = d.Get("features"); feats && feats->IsArray()) {
                    for (const auto& f : feats->Items()) {
                        if (f.IsString()) {
                            dep.features.push_back(f.Text());
                        }
                    }
                }
                ver.deps.push_back(std::move(dep));
            }
        }
        if (const auto* feats = obj.Get("features"); feats && feats->IsObject()) {
            for (const auto& [fk, fv] : feats->Members()) {
                if (!fv.IsArray()) {
                    continue;
                }
                auto& dst = ver.features[fk];
                for (const auto& item : fv.Items()) {
                    if (item.IsString()) {
                        dst.push_back(item.Text());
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

} // namespace

std::expected<std::vector<RegistryIndexVersion>, Error> try_read_cached_sparse_index(
    const RegistryConfig& cfg, const std::string& pkg_name) {
    const auto cache_root = try_registry_cache_root();
    if (!cache_root) {
        return std::unexpected(cache_root.error());
    }
    const auto rel = try_sparse_index_relpath(pkg_name);
    if (!rel) {
        return std::unexpected(rel.error());
    }
    const fs::path cache_file = *cache_root / registry_dir_id(cfg.canonical_url) / *rel;
    std::error_code ec;
    if (!fs::is_regular_file(cache_file, ec)) {
        return std::vector<RegistryIndexVersion>{};
    }
    std::ifstream f(cache_file, std::ios::binary);
    if (!f) {
        return std::vector<RegistryIndexVersion>{};
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return parse_sparse_ndjson(ss.str(), pkg_name);
}

// Wave R6: remove once cli/lsp switch to Try*
std::vector<RegistryIndexVersion> read_cached_sparse_index(const RegistryConfig& cfg,
                                                           const std::string& pkg_name) {
    auto res = try_read_cached_sparse_index(cfg, pkg_name);
    if (!res) {
        throw res.error();
    }
    return std::move(*res);
}

std::expected<std::vector<RegistryIndexVersion>, Error> try_fetch_sparse_index(
    const RegistryConfig& cfg, const std::string& pkg_name, bool offline) {
    const auto rel_res = try_sparse_index_relpath(pkg_name);
    if (!rel_res) {
        return std::unexpected(rel_res.error());
    }
    const std::string& rel = *rel_res;
    const auto cache_root = try_registry_cache_root();
    if (!cache_root) {
        return std::unexpected(cache_root.error());
    }
    const fs::path cache_dir = *cache_root / registry_dir_id(cfg.canonical_url);
    const fs::path cache_file = cache_dir / rel;
    fs::path etag_file = cache_file;
    etag_file += ".etag";

    std::error_code ec;
    const bool has_cache = fs::is_regular_file(cache_file, ec);
    if (offline) {
        if (!has_cache) {
            return reg_error("PKG0002", "registry index for '" + pkg_name +
                                            "' is not cached and --offline was requested");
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
    if (!resp) {
        return std::unexpected(resp.error());
    }
    if (resp->status == 304) {
        if (!has_cache) {
            return reg_error("PKG0002",
                             "registry returned 304 Not Modified without cached index for '" +
                                 pkg_name + "'");
        }
        std::ifstream f(cache_file, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        return parse_sparse_ndjson(ss.str(), pkg_name);
    }
    if (resp->status == 404) {
        return reg_error("PKG0002",
                         "package '" + pkg_name + "' not found in registry " + cfg.canonical_url);
    }
    if (resp->status != 200) {
        return reg_error("PKG0002", "failed to fetch registry index for '" + pkg_name + "' (HTTP " +
                                        std::to_string(resp->status) + "): " +
                                        body_error_hint(*resp));
    }

    const std::string body_str = json_text_view(resp->body);
    auto parsed = parse_sparse_ndjson(body_str, pkg_name);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    if (auto wrote = registry_internal::atomic_write_text(cache_file, body_str, false); !wrote) {
        return std::unexpected(wrote.error());
    }
    if (const auto eit = resp->headers.find("etag");
        eit != resp->headers.end() && !eit->second.empty() && valid_http_hdr_val(eit->second)) {
        if (auto wrote = registry_internal::atomic_write_text(etag_file, eit->second + "\n", false);
            !wrote) {
            return std::unexpected(wrote.error());
        }
    } else {
        fs::remove(etag_file, ec);
    }
    return parsed;
}

// Wave R6: remove once cli/lsp switch to Try*
std::vector<RegistryIndexVersion> fetch_sparse_index(const RegistryConfig& cfg,
                                                     const std::string& pkg_name, bool offline) {
    auto res = try_fetch_sparse_index(cfg, pkg_name, offline);
    if (!res) {
        throw res.error();
    }
    return std::move(*res);
}

std::expected<fs::path, Error> try_registry_checkout(const RegistryConfig& cfg,
                                                     const std::string& pkg_name,
                                                     const std::string& version,
                                                     const std::string& expected_archive_sha256,
                                                     const std::string& expected_tree_blake3,
                                                     GitFetch fetch) {
    if (!valid_registry_package_name(pkg_name) || !parse_semver(version) ||
        !is_lower_hex64(expected_archive_sha256) ||
        (!expected_tree_blake3.empty() && !is_lower_hex64(expected_tree_blake3))) {
        return reg_error("PKG0007", "invalid registry package selector for " + shown(pkg_name));
    }

    const auto cache_root = try_registry_cache_root();
    if (!cache_root) {
        return std::unexpected(cache_root.error());
    }
    const fs::path reg_cache = *cache_root / registry_dir_id(cfg.canonical_url) / "src";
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
        const auto got_sum = try_tree_checksum(final_dir);
        if (!got_sum) {
            return std::unexpected(got_sum.error());
        }
        if (!expected_tree_blake3.empty() && *got_sum != expected_tree_blake3) {
            return reg_error("PKG0007", "cached registry package '" + pkg_name + "' (" + version +
                                            ") content does not match expected tree_checksum");
        }
        const fs::path out_dir = canon_dir(final_dir);
        origin_map()[out_dir] =
            RegistryOrigin{cfg.canonical_url, pkg_name, version, expected_archive_sha256, *got_sum};
        return out_dir;
    }

    if (fetch == GitFetch::offline) {
        return reg_error("PKG0002", "registry package '" + pkg_name + "' " + version +
                                        " is not cached and --offline was requested");
    }
    if (fetch == GitFetch::unprepared) {
        return reg_error("PKG0002", "registry package '" + pkg_name + "' " + version +
                                        " is not fetched yet; run `agni fetch`");
    }

    const std::string url =
        cfg.dl_url + "/" + pkg_name + "/" + version + "/" + expected_archive_sha256 + ".tar.gz";
    const auto resp = http_request("GET", url, {}, nullptr, max_registry_archive_bytes);
    if (!resp) {
        return std::unexpected(resp.error());
    }
    if (resp->status != 200) {
        return reg_error("PKG0002", "failed to download registry archive for '" + pkg_name + "' " +
                                        version + " (HTTP " + std::to_string(resp->status) +
                                        "): " + body_error_hint(*resp));
    }

    const std::string got_sha = crux::sha256_hex(
        std::string_view(reinterpret_cast<const char*>(resp->body.data()), resp->body.size()));
    if (got_sha != expected_archive_sha256) {
        return reg_error("PKG0007", "archive_sha256 mismatch for '" + pkg_name + "' " + version +
                                        ": expected " + expected_archive_sha256 + ", got " +
                                        got_sha);
    }

    auto staging = TempDirGuard::create(reg_cache, "stage");
    if (!staging) {
        return std::unexpected(staging.error());
    }
    if (auto unpacked = try_unpack_verified_tar_gz(resp->body, staging->dir); !unpacked) {
        return std::unexpected(unpacked.error());
    }
    const auto got_tree = try_tree_checksum(staging->dir);
    if (!got_tree) {
        return std::unexpected(got_tree.error());
    }
    if (!expected_tree_blake3.empty() && *got_tree != expected_tree_blake3) {
        return reg_error("PKG0007", "registry package '" + pkg_name + "' " + version +
                                        " extracted tree checksum mismatch: expected " +
                                        expected_tree_blake3 + ", got " + *got_tree);
    }

    fs::create_directories(reg_cache, ec);
    fs::rename(staging->dir, final_dir, ec);
    if (ec) {
        if (fs::is_directory(final_dir, ec) && !fs::is_symlink(final_dir, ec)) {
            const auto existing_tree = try_tree_checksum(final_dir);
            if (!existing_tree) {
                return std::unexpected(existing_tree.error());
            }
            if (!expected_tree_blake3.empty() && *existing_tree != expected_tree_blake3) {
                return reg_error("PKG0007", "cached registry package tree mismatch");
            }
        } else {
            return reg_error("PKG0002",
                             "cannot commit staged registry package to " + final_dir.string());
        }
    } else {
        staging->dir.clear();
    }

    const fs::path out_dir = canon_dir(final_dir);
    origin_map()[out_dir] =
        RegistryOrigin{cfg.canonical_url, pkg_name, version, expected_archive_sha256, *got_tree};
    return out_dir;
}

// Wave R6: remove once cli/lsp switch to Try*
fs::path registry_checkout(const RegistryConfig& cfg, const std::string& pkg_name,
                           const std::string& version, const std::string& expected_archive_sha256,
                           const std::string& expected_tree_blake3, GitFetch fetch) {
    auto res = try_registry_checkout(cfg, pkg_name, version, expected_archive_sha256,
                                     expected_tree_blake3, fetch);
    if (!res) {
        throw res.error();
    }
    return std::move(*res);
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

} // namespace crux::project
