#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "registry_source.hpp"

#include "package/Discovery.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "toml_include.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{

using RegistryInternal::BodyErrorHint;
using RegistryInternal::HttpRequest;
using RegistryInternal::JsonTextView;
using RegistryInternal::RegError;
using RegistryInternal::Shown;
using RegistryInternal::TrimCopy;
using RegistryInternal::UrlEncode;

} // namespace

auto try_registry_publish(const Fs::path& projectRoot, const std::string& registryOpt, bool dryRun, bool allowDirty)
    -> std::expected<PublishSummary, Error>
{
    std::error_code rootEc;
    const Fs::path k_Root = Fs::canonical(projectRoot, rootEc);
    if (rootEc)
    {
        return RegError("PKG0002", "cannot resolve project directory: " + projectRoot.string());
    }
    const auto k_ManifestOpt = FindManifestFile(k_Root);
    if (!k_ManifestOpt)
    {
        return RegError("PKG0002", "no agni.toml found in " + k_Root.string());
    }
    const std::ifstream k_Mf(*k_ManifestOpt, std::ios::binary);
    if (!k_Mf)
    {
        return RegError("PKG0002", "cannot read manifest " + k_ManifestOpt->string());
    }
    std::ostringstream ss;
    ss << k_Mf.rdbuf();
    auto manifestRes = Agni::TryParseToml(ss.str(), k_ManifestOpt->string());
    if (!manifestRes)
    {
        return RegError("PKG0001", "invalid TOML in manifest: " + manifestRes.error().description);
    }
    const toml::table& manifest = *manifestRes;

    const auto* pkg = manifest["package"].as_table();
    if (!pkg)
    {
        return RegError("PKG0001", "publish requires [package] table");
    }
    const auto* name = (*pkg)["name"].as_string();
    const auto* version = (*pkg)["version"].as_string();
    const auto* desc = (*pkg)["description"].as_string();
    const auto* lic = (*pkg)["license"].as_string();
    if (!name || !valid_registry_package_name(name->get()))
    {
        return RegError("PKG0001", "invalid or missing [package].name for publishing (1..64 lowercase ASCII "
                                   "[a-z][a-z0-9_-]*, no --/__ or trailing -/_)");
    }
    if (!version || !parse_semver(version->get()) || version->get().find('+') != std::string::npos)
    {
        return RegError("PKG0001", "invalid or missing [package].version for publishing (SemVer X.Y.Z without +build)");
    }
    if (!desc || TrimCopy(desc->get()).empty())
    {
        return RegError("PKG0001", "publish requires non-empty [package].description");
    }
    if (!lic || TrimCopy(lic->get()).empty())
    {
        return RegError("PKG0001", "publish requires non-empty [package].license");
    }

    if (const auto* deps = manifest["dependencies"].as_table())
    {
        for (const auto& [alias, node] : *deps)
        {
            if (const auto* tbl = node.as_table())
            {
                if (tbl->contains("path") || tbl->contains("git"))
                {
                    return RegError("PKG0001", "published packages cannot have `path` or `git` dependencies ('" +
                                                   std::string(alias.str()) + "')");
                }
            }
        }
    }

    if (!allowDirty)
    {
        std::error_code ec;
        Fs::path probe = k_Root;
        Fs::path gitRoot;
        for (;;)
        {
            if (Fs::exists(probe / ".git", ec))
            {
                gitRoot = std::move(probe);
                break;
            }
            if (probe == probe.parent_path())
            {
                break;
            }
            probe = probe.parent_path();
        }
        if (!gitRoot.empty())
        {
            const auto k_Out = TryCaptureProcess(
                {"git", "-C", k_Root.string(), "status", "--porcelain", "--untracked-files=normal", "."},
                size_t{64} * 1024);
            if (!k_Out)
            {
                return RegError("PKG0002", k_Out.error());
            }
            if (k_Out->m_ExitCode == 0 && !TrimCopy(k_Out->m_Out).empty())
            {
                return RegError("PKG0001", "working tree has uncommitted changes; commit or pass --allow-dirty");
            }
        }
    }

    const auto k_Packed = try_pack_package_tar_gz(k_Root);
    if (!k_Packed)
    {
        return std::unexpected(k_Packed.error());
    }
    const auto k_Cfg = try_resolve_registry_config(k_Root, registryOpt, dryRun, !dryRun);
    if (!k_Cfg)
    {
        return std::unexpected(k_Cfg.error());
    }

    PublishSummary summary;
    summary.name = name->get();
    summary.version = version->get();
    summary.registry = k_Cfg->canonical_url;
    summary.archive_sha256 = k_Packed->archive_sha256;
    summary.tree_blake3 = k_Packed->tree_blake3;
    summary.uncompressed_bytes = k_Packed->uncompressed_bytes;
    summary.compressed_bytes = k_Packed->bytes.size();
    summary.files = k_Packed->files;
    summary.dry_run = dryRun;

    if (dryRun)
    {
        return summary;
    }

    const auto k_Tok = try_load_registry_token(*k_Cfg);
    if (!k_Tok)
    {
        return std::unexpected(k_Tok.error());
    }
    if (!*k_Tok)
    {
        return RegError("PKG0002", "not logged in to " + k_Cfg->canonical_url + "; run `agni login`");
    }

    const std::string k_PutUrl =
        k_Cfg->api_url + "/packages/" + UrlEncode(summary.name) + "/" + UrlEncode(summary.version);
    const auto k_Resp = HttpRequest("PUT", k_PutUrl,
                                    {{"Authorization", "Bearer " + **k_Tok},
                                     {"Content-Type", "application/gzip"},
                                     {"X-Archive-Sha256", k_Packed->archive_sha256}},
                                    &k_Packed->bytes, size_t{256} * 1024);
    if (!k_Resp)
    {
        return std::unexpected(k_Resp.error());
    }

    if (k_Resp->m_Status == 409)
    {
        return RegError("PKG0001", "publish rejected (409 Conflict): " + BodyErrorHint(*k_Resp));
    }
    if (k_Resp->m_Status == 400 || k_Resp->m_Status == 413)
    {
        return RegError("PKG0001",
                        "publish rejected (" + std::to_string(k_Resp->m_Status) + "): " + BodyErrorHint(*k_Resp));
    }
    if (k_Resp->m_Status == 401 || k_Resp->m_Status == 403 || k_Resp->m_Status == 429 || k_Resp->m_Status < 200 ||
        k_Resp->m_Status >= 300)
    {
        return RegError("PKG0002",
                        "publish failed (HTTP " + std::to_string(k_Resp->m_Status) + "): " + BodyErrorHint(*k_Resp));
    }
    return summary;
}

auto try_registry_yank(const RegistryConfig& cfg, const std::string& pkgName, const std::string& version, bool undo,
                       const std::string& reason) -> std::expected<void, Error>
{
    if (!valid_registry_package_name(pkgName) || !parse_semver(version))
    {
        return RegError("PKG0001", "yank requires <pkg>@<version> with valid package name and SemVer");
    }
    const auto k_Tok = try_load_registry_token(cfg);
    if (!k_Tok)
    {
        return std::unexpected(k_Tok.error());
    }
    if (!*k_Tok)
    {
        return RegError("PKG0002", "not logged in to " + cfg.canonical_url + "; run `agni login`");
    }
    const std::string k_Url =
        cfg.api_url + "/packages/" + UrlEncode(pkgName) + "/" + UrlEncode(version) + (undo ? "/unyank" : "/yank");
    auto body = Agni::Protocol::Json::Object();
    if (!reason.empty() && !undo)
    {
        body.Set("reason", Agni::Protocol::Json::String(reason));
    }
    const std::string k_BodyS = body.Dump();
    const std::vector<uint8_t> k_BodyBytes(k_BodyS.begin(), k_BodyS.end());
    const auto k_Resp =
        HttpRequest("POST", k_Url, {{"Authorization", "Bearer " + **k_Tok}, {"Content-Type", "application/json"}},
                    &k_BodyBytes, size_t{64} * 1024);
    if (!k_Resp)
    {
        return std::unexpected(k_Resp.error());
    }
    if (k_Resp->m_Status < 200 || k_Resp->m_Status >= 300)
    {
        return RegError("PKG0002", std::string(undo ? "unyank" : "yank") + " failed (HTTP " +
                                       std::to_string(k_Resp->m_Status) + "): " + BodyErrorHint(*k_Resp));
    }
    return {};
}

auto try_registry_owners(const RegistryConfig& cfg, const std::string& pkgName)
    -> std::expected<std::vector<std::pair<std::string, std::string>>, Error>
{
    if (!valid_registry_package_name(pkgName))
    {
        return RegError("PKG0001", "invalid registry package name: " + Shown(pkgName));
    }
    std::vector<std::pair<std::string, std::string>> headers;
    const auto k_Tok = try_load_registry_token(cfg);
    if (!k_Tok)
    {
        return std::unexpected(k_Tok.error());
    }
    if (*k_Tok)
    {
        headers.emplace_back("Authorization", "Bearer " + **k_Tok);
    }
    const std::string k_Url = cfg.api_url + "/packages/" + UrlEncode(pkgName) + "/owners";
    const auto k_Resp = HttpRequest("GET", k_Url, headers, nullptr, size_t{64} * 1024);
    if (!k_Resp)
    {
        return std::unexpected(k_Resp.error());
    }
    if (k_Resp->m_Status != 200)
    {
        return RegError("PKG0002", "failed to list owners for '" + pkgName + "' (HTTP " +
                                       std::to_string(k_Resp->m_Status) + "): " + BodyErrorHint(*k_Resp));
    }
    auto jOutcome = Agni::Protocol::TryParseJson(JsonTextView(k_Resp->m_Body));
    if (!jOutcome.m_Value)
    {
        return RegError("PKG0002", std::string("malformed JSON from registry owners: ") + jOutcome.m_Error);
    }
    const auto& j = *jOutcome.m_Value;
    std::vector<std::pair<std::string, std::string>> out;
    const auto* arr = j.IsArray() ? &j : j.Get("owners");
    if (arr && arr->IsArray())
    {
        for (const auto& item : arr->Items())
        {
            if (item.IsObject())
            {
                const auto* login = item.StringAt("github_login");
                const auto* added = item.StringAt("added_at");
                if (login)
                {
                    out.emplace_back(*login, added ? *added : std::string{});
                }
            }
        }
    }
    return out;
}

auto try_registry_owner_mutate(const RegistryConfig& cfg, const std::string& pkgName, const std::string& githubLogin,
                               bool add) -> std::expected<void, Error>
{
    if (!valid_registry_package_name(pkgName) || githubLogin.empty() || githubLogin.size() > 64)
    {
        return RegError("PKG0001", "invalid package name or GitHub login for owner update");
    }
    const auto k_Tok = try_load_registry_token(cfg);
    if (!k_Tok)
    {
        return std::unexpected(k_Tok.error());
    }
    if (!*k_Tok)
    {
        return RegError("PKG0002", "not logged in to " + cfg.canonical_url + "; run `agni login`");
    }
    if (add)
    {
        auto body = Agni::Protocol::Json::Object();
        body.Set("github_login", Agni::Protocol::Json::String(githubLogin));
        const std::string k_BodyS = body.Dump();
        const std::vector<uint8_t> k_BodyBytes(k_BodyS.begin(), k_BodyS.end());
        const auto k_Resp = HttpRequest("POST", cfg.api_url + "/packages/" + UrlEncode(pkgName) + "/owners",
                                        {{"Authorization", "Bearer " + **k_Tok}, {"Content-Type", "application/json"}},
                                        &k_BodyBytes, size_t{64} * 1024);
        if (!k_Resp)
        {
            return std::unexpected(k_Resp.error());
        }
        if (k_Resp->m_Status < 200 || k_Resp->m_Status >= 300)
        {
            return RegError("PKG0002", "failed to add owner '" + githubLogin + "' (HTTP " +
                                           std::to_string(k_Resp->m_Status) + "): " + BodyErrorHint(*k_Resp));
        }
    }
    else
    {
        const auto k_Resp =
            HttpRequest("DELETE", cfg.api_url + "/packages/" + UrlEncode(pkgName) + "/owners/" + UrlEncode(githubLogin),
                        {{"Authorization", "Bearer " + **k_Tok}}, nullptr, size_t{64} * 1024);
        if (!k_Resp)
        {
            return std::unexpected(k_Resp.error());
        }
        if (k_Resp->m_Status < 200 || k_Resp->m_Status >= 300)
        {
            return RegError("PKG0002", "failed to remove owner '" + githubLogin + "' (HTTP " +
                                           std::to_string(k_Resp->m_Status) + "): " + BodyErrorHint(*k_Resp));
        }
    }
    return {};
}

} // namespace Agni::Project
