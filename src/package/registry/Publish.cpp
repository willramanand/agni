#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "registry_source.hpp"

#include "package/discovery.h"
#include "platform/subprocess.h"
#include "protocol/Json.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <toml.hpp>

namespace crux::project {
namespace fs = std::filesystem;
namespace {

using registry_internal::body_error_hint;
using registry_internal::fail;
using registry_internal::http_request;
using registry_internal::json_text_view;
using registry_internal::shown;
using registry_internal::trim_copy;
using registry_internal::url_encode;

} // namespace

PublishSummary registry_publish(const fs::path& project_root, const std::string& registry_opt,
                                bool dry_run, bool allow_dirty) {
    const fs::path root = fs::canonical(project_root);
    const auto manifest_opt = FindManifestFile(root);
    if (!manifest_opt) {
        fail("PKG0002", "no agni.toml found in " + root.string());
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
            const auto out = CaptureProcess({"git", "-C", root.string(), "status", "--porcelain",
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
    auto body = Agni::Protocol::Json::Object();
    if (!reason.empty() && !undo) {
        body.Set("reason", Agni::Protocol::Json::String(reason));
    }
    const std::string body_s = body.Dump();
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
    auto j_outcome = Agni::Protocol::TryParseJson(json_text_view(resp.body));
    if (!j_outcome.m_Value) {
        fail("PKG0002", std::string("malformed JSON from registry owners: ") + j_outcome.m_Error);
    }
    const auto& j = *j_outcome.m_Value;
    std::vector<std::pair<std::string, std::string>> out;
    const auto* arr = j.IsArray() ? &j : j.Get("owners");
    if (arr && arr->IsArray()) {
        for (const auto& item : arr->Items()) {
            if (item.IsObject()) {
                const auto* login = item.StringAt("github_login");
                const auto* added = item.StringAt("added_at");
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
        auto body = Agni::Protocol::Json::Object();
        body.Set("github_login", Agni::Protocol::Json::String(github_login));
        const std::string body_s = body.Dump();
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
