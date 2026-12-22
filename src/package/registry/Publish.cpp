#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "RegistrySource.hpp"

#include "package/Discovery.hpp"
#include "package/Paths.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "TomlInclude.hpp"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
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
using RegistryInternal::HydrateConfigJson;
using RegistryInternal::JsonTextView;
using RegistryInternal::RegError;
using RegistryInternal::RegistryDirId;
using RegistryInternal::Shown;
using RegistryInternal::TrimCopy;
using RegistryInternal::UrlEncode;

constexpr size_t k_MaxPublishDeps = 64;

void InvalidateSparseIndexMeta(const RegistryConfig& cfg, std::string_view pkgName)
{
    const auto k_CacheRoot = TryRegistryCacheRoot();
    const auto k_Rel = TrySparseIndexRelpath(pkgName);
    if (!k_CacheRoot || !k_Rel)
    {
        return;
    }
    Fs::path metaFile = *k_CacheRoot / RegistryDirId(cfg.m_CanonicalUrl) / *k_Rel;
    metaFile += ".meta";
    std::error_code ec;
    Fs::remove(metaFile, ec);
}

auto AsciiLowerCopy(std::string_view s) -> std::string
{
    std::string out(s);
    for (char& c : out)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

auto HasAgniSourceFile(const Fs::path& root) -> bool
{
    std::error_code ec;
    Fs::recursive_directory_iterator it(root, Fs::directory_options::skip_permission_denied, ec);
    const Fs::recursive_directory_iterator k_End;
    for (; !ec && it != k_End; it.increment(ec))
    {
        const Fs::path& p = it->path();
        const std::string k_Base = AsciiLowerCopy(p.filename().string());
        std::error_code stEc;
        const bool k_IsSymlink = Fs::is_symlink(p, stEc);
        if (k_IsSymlink)
        {
            it.disable_recursion_pending();
            continue;
        }
        const bool k_IsDir = Fs::is_directory(p, stEc);
        if (k_IsDir)
        {
            if (k_Base == ".git" || k_Base == ".agni" || k_Base == "target" || k_Base == "build" ||
                k_Base.starts_with("build-"))
            {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (Fs::is_regular_file(p, stEc) && p.extension() == ".agni")
        {
            return true;
        }
    }
    return false;
}

} // namespace

auto TryRegistryPublish(const Fs::path& projectRoot, const std::string& registryOpt, bool dryRun, bool allowDirty)
    -> std::expected<PublishSummary, Error>
{
    std::error_code rootEc;
    const Fs::path k_Root = Fs::canonical(projectRoot, rootEc);
    if (rootEc)
    {
        return RegError("PKG0002", "cannot resolve project directory: " + projectRoot.string());
    }

    // Resolve registry configuration without network first so auth and pre-flight checks fail fast.
    auto cfgRes = TryResolveRegistryConfig(k_Root, registryOpt, dryRun, false);
    if (!cfgRes)
    {
        return std::unexpected(cfgRes.error());
    }
    RegistryConfig cfg = std::move(*cfgRes);

    std::optional<std::string> token;
    if (!dryRun)
    {
        const auto k_Tok = TryLoadRegistryToken(cfg);
        if (!k_Tok)
        {
            return std::unexpected(k_Tok.error());
        }
        if (!*k_Tok)
        {
            return RegError("PKG0002", "not logged in to " + cfg.m_CanonicalUrl + "; run `agni login`");
        }
        token = *k_Tok;
    }

    const auto k_ManifestOpt = FindManifestFile(k_Root);
    if (!k_ManifestOpt)
    {
        return RegError("PKG0002", "no agni.toml found in " + k_Root.string());
    }
    std::error_code mfEc;
    const auto k_MfSize = Fs::file_size(*k_ManifestOpt, mfEc);
    if (mfEc)
    {
        return RegError("PKG0002", "cannot stat manifest " + k_ManifestOpt->string());
    }
    if (k_MfSize > k_MaxRegistryManifestBytes)
    {
        return RegError("PKG0001",
                        "manifest exceeds maximum registry size of 256 KiB (" + std::to_string(k_MfSize) + " bytes)");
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
        return RegError("PKG0001", "invalid TOML in manifest: " + manifestRes.error().m_Description);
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
    if (!name || !ValidRegistryPackageName(name->get()))
    {
        return RegError("PKG0001", "invalid or missing [package].name for publishing (1..64 lowercase ASCII "
                                   "[a-z][a-z0-9_-]*, no --/__ or trailing -/_)");
    }
    if (!version || !ParseSemver(version->get()) || version->get().find('+') != std::string::npos)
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

    // Validate declared entry (or default src/main.agni / src/lib.agni) exists inside the package.
    Fs::path entryPath;
    if (const auto* entryNode = pkg->get("entry"))
    {
        const auto* entryStr = entryNode->as_string();
        if (!entryStr || TrimCopy(entryStr->get()).empty())
        {
            return RegError("PKG0001", "[package].entry must be a non-empty string path");
        }
        auto contained = Agni::Project::Internal::ContainedPath(k_Root, entryStr->get());
        if (!contained)
        {
            return std::unexpected(contained.error());
        }
        entryPath = std::move(*contained);
    }
    else
    {
        std::error_code eec;
        if (Fs::is_regular_file(k_Root / "src" / "main.agni", eec))
        {
            entryPath = k_Root / "src" / "main.agni";
        }
        else
        {
            entryPath = k_Root / "src" / "lib.agni";
        }
    }
    {
        std::error_code eec;
        if (!Fs::is_regular_file(entryPath, eec))
        {
            return RegError("PKG0001", "missing package entry file: " + entryPath.string());
        }
        if (entryPath.extension() != ".agni")
        {
            return RegError("PKG0001", "package entry file must have .agni extension: " + entryPath.string());
        }
    }

    if (const auto* deps = manifest["dependencies"].as_table())
    {
        if (deps->size() > k_MaxPublishDeps)
        {
            return RegError("PKG0001", "published packages cannot declare more than " +
                                           std::to_string(k_MaxPublishDeps) + " dependencies (found " +
                                           std::to_string(deps->size()) + ")");
        }
        for (const auto& [alias, node] : *deps)
        {
            const std::string k_AliasStr(alias.str());
            std::string depPkgName = k_AliasStr;
            std::string reqVersion;
            if (const auto* shorthand = node.as_string())
            {
                reqVersion = shorthand->get();
            }
            else if (const auto* tbl = node.as_table())
            {
                if (tbl->contains("path") || tbl->contains("git"))
                {
                    return RegError("PKG0001", "published packages cannot have `path` or `git` dependencies ('" +
                                                   k_AliasStr + "')");
                }
                if (const auto* pkgOverride = (*tbl)["package"].as_string())
                {
                    depPkgName = pkgOverride->get();
                }
                else if (tbl->contains("package"))
                {
                    return RegError("PKG0001", "dependency '" + k_AliasStr + "' package must be a string");
                }
                if (const auto* ver = (*tbl)["version"].as_string())
                {
                    reqVersion = ver->get();
                }
                else
                {
                    return RegError("PKG0001", "dependency '" + k_AliasStr + "' requires a string `version`");
                }
            }
            else
            {
                return RegError("PKG0001", "dependency '" + k_AliasStr + "' must be a version string or table");
            }
            if (!ValidRegistryPackageName(depPkgName))
            {
                return RegError("PKG0001", "invalid dependency package name '" + Shown(depPkgName) + "'");
            }
            if (!ValidSemverReq(reqVersion))
            {
                return RegError("PKG0001", "dependency '" + k_AliasStr +
                                               "' version must be a valid semver "
                                               "requirement");
            }
        }
    }

    if (!HasAgniSourceFile(k_Root))
    {
        return RegError("PKG0001", "package must contain at least one .agni source file");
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

    // Check sparse index before packing/uploading up to 10 MiB to fail fast on duplicate versions.
    if (!dryRun)
    {
        if (const auto k_Existing = TryFetchSparseIndex(cfg, name->get(), false))
        {
            for (const auto& iv : *k_Existing)
            {
                if (iv.m_Vers == version->get())
                {
                    return RegError("PKG0001", "publish rejected (409 Conflict): " + name->get() + " " +
                                                   version->get() + " already exists in registry");
                }
            }
        }
    }

    const auto k_Packed = TryPackPackageTarGz(k_Root);
    if (!k_Packed)
    {
        return std::unexpected(k_Packed.error());
    }

    PublishSummary summary;
    summary.m_Name = name->get();
    summary.m_Version = version->get();
    summary.m_Registry = cfg.m_CanonicalUrl;
    summary.m_ArchiveSha256 = k_Packed->m_ArchiveSha256;
    summary.m_TreeBlake3 = k_Packed->m_TreeBlake3;
    summary.m_UncompressedBytes = k_Packed->m_UncompressedBytes;
    summary.m_CompressedBytes = k_Packed->m_Bytes.size();
    summary.m_Files = k_Packed->m_Files;
    summary.m_DryRun = dryRun;

    if (dryRun)
    {
        return summary;
    }

    if (!cfg.m_ConfigHydrated && cfg.m_FillApi)
    {
        if (auto ok = HydrateConfigJson(cfg, false, true, cfg.m_FillApi, cfg.m_FillIndex, cfg.m_FillDl); !ok)
        {
            return std::unexpected(ok.error());
        }
        cfg.m_ConfigHydrated = true;
    }

    const std::string k_PutUrl =
        cfg.m_ApiUrl + "/packages/" + UrlEncode(summary.m_Name) + "/" + UrlEncode(summary.m_Version);
    const auto k_Resp = HttpRequest("PUT", k_PutUrl,
                                    {{"Authorization", "Bearer " + *token},
                                     {"Content-Type", "application/gzip"},
                                     {"X-Archive-Sha256", k_Packed->m_ArchiveSha256}},
                                    &k_Packed->m_Bytes, size_t{256} * 1024);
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
    InvalidateSparseIndexMeta(cfg, summary.m_Name);
    return summary;
}

auto TryRegistryYank(const RegistryConfig& cfg, const std::string& pkgName, const std::string& version, bool undo,
                     const std::string& reason) -> std::expected<void, Error>
{
    if (!ValidRegistryPackageName(pkgName) || !ParseSemver(version))
    {
        return RegError("PKG0001", "yank requires <pkg>@<version> with valid package name and SemVer");
    }
    const auto k_Tok = TryLoadRegistryToken(cfg);
    if (!k_Tok)
    {
        return std::unexpected(k_Tok.error());
    }
    if (!*k_Tok)
    {
        return RegError("PKG0002", "not logged in to " + cfg.m_CanonicalUrl + "; run `agni login`");
    }
    const std::string k_Url =
        cfg.m_ApiUrl + "/packages/" + UrlEncode(pkgName) + "/" + UrlEncode(version) + (undo ? "/unyank" : "/yank");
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
    InvalidateSparseIndexMeta(cfg, pkgName);
    return {};
}

auto TryRegistryOwners(const RegistryConfig& cfg, const std::string& pkgName)
    -> std::expected<std::vector<std::pair<std::string, std::string>>, Error>
{
    if (!ValidRegistryPackageName(pkgName))
    {
        return RegError("PKG0001", "invalid registry package name: " + Shown(pkgName));
    }
    std::vector<std::pair<std::string, std::string>> headers;
    const auto k_Tok = TryLoadRegistryToken(cfg);
    if (!k_Tok)
    {
        return std::unexpected(k_Tok.error());
    }
    if (*k_Tok)
    {
        headers.emplace_back("Authorization", "Bearer " + **k_Tok);
    }
    const std::string k_Url = cfg.m_ApiUrl + "/packages/" + UrlEncode(pkgName) + "/owners";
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

auto TryRegistryOwnerMutate(const RegistryConfig& cfg, const std::string& pkgName, const std::string& githubLogin,
                            bool add) -> std::expected<void, Error>
{
    if (!ValidRegistryPackageName(pkgName) || githubLogin.empty() || githubLogin.size() > 64)
    {
        return RegError("PKG0001", "invalid package name or GitHub login for owner update");
    }
    const auto k_Tok = TryLoadRegistryToken(cfg);
    if (!k_Tok)
    {
        return std::unexpected(k_Tok.error());
    }
    if (!*k_Tok)
    {
        return RegError("PKG0002", "not logged in to " + cfg.m_CanonicalUrl + "; run `agni login`");
    }
    if (add)
    {
        auto body = Agni::Protocol::Json::Object();
        body.Set("github_login", Agni::Protocol::Json::String(githubLogin));
        const std::string k_BodyS = body.Dump();
        const std::vector<uint8_t> k_BodyBytes(k_BodyS.begin(), k_BodyS.end());
        const auto k_Resp = HttpRequest("POST", cfg.m_ApiUrl + "/packages/" + UrlEncode(pkgName) + "/owners",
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
        const auto k_Resp = HttpRequest(
            "DELETE", cfg.m_ApiUrl + "/packages/" + UrlEncode(pkgName) + "/owners/" + UrlEncode(githubLogin),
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
