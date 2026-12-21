#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "RegistrySource.hpp"

#include "DiagnosticRender.hpp"
#include "package/Error.hpp"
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

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{

using RegistryInternal::BodyErrorHint;
using RegistryInternal::HttpRequest;
using RegistryInternal::IsLowerHex64;
using RegistryInternal::JsonTextView;
using RegistryInternal::RegError;
using RegistryInternal::RegistryDirId;
using RegistryInternal::Shown;
using RegistryInternal::TempDirGuard;
using RegistryInternal::TrimCopy;

// ---------- Sparse Index JSON Parsing ----------

auto ParseSparseNdjson(std::string_view raw, std::string_view expectedPkg)
    -> std::expected<std::vector<RegistryIndexVersion>, Error>
{
    std::vector<RegistryIndexVersion> out;
    size_t pos = 0;
    while (pos <= raw.size())
    {
        size_t end = raw.find('\n', pos);
        if (end == std::string_view::npos)
        {
            end = raw.size();
        }
        const std::string k_Line = TrimCopy(raw.substr(pos, end - pos));
        pos = end + 1;
        if (k_Line.empty())
        {
            continue;
        }
        auto objOutcome = Agni::Protocol::TryParseJson(k_Line);
        if (!objOutcome.m_Value)
        {
            return RegError("PKG0007", "invalid JSON in registry sparse index for " + Shown(expectedPkg));
        }
        const auto& obj = *objOutcome.m_Value;
        if (!obj.IsObject())
        {
            return RegError("PKG0007", "sparse index line is not a JSON object");
        }
        RegistryIndexVersion ver;
        const auto* name = obj.StringAt("name");
        const auto* vers = obj.StringAt("vers");
        const auto* cksum = obj.StringAt("cksum");
        const auto* tree = obj.StringAt("tree_blake3");
        if (!name || !vers || !cksum || !tree || *name != expectedPkg || !ParseSemver(*vers) || !IsLowerHex64(*cksum) ||
            !IsLowerHex64(*tree))
        {
            return RegError("PKG0007", "corrupt sparse index metadata entry for " + Shown(expectedPkg));
        }
        ver.m_Name = *name;
        ver.m_Vers = *vers;
        ver.m_Cksum = *cksum;
        ver.m_TreeBlake3 = *tree;
        if (const auto* yanked = obj.Get("yanked"); yanked && yanked->IsBoolean())
        {
            ver.m_Yanked = yanked->AsBoolean();
        }
        if (const auto* deps = obj.Get("deps"); deps && deps->IsArray())
        {
            for (const auto& d : deps->Items())
            {
                if (!d.IsObject())
                {
                    return RegError("PKG0007", "invalid dependency record in sparse index");
                }
                RegistryIndexDep dep;
                const auto* dn = d.StringAt("name");
                const auto* dr = d.StringAt("req");
                if (!dn || !dr)
                {
                    return RegError("PKG0007", "missing dependency name/req in sparse index");
                }
                dep.m_Name = *dn;
                if (const auto* pkg = d.StringAt("package"); pkg && !pkg->empty())
                {
                    dep.m_Package = *pkg;
                }
                else
                {
                    dep.m_Package = dep.m_Name;
                }
                dep.m_Req = *dr;
                if (const auto* reg = d.StringAt("registry"); reg && !reg->empty())
                {
                    dep.m_Registry = *reg;
                }
                if (const auto* df = d.Get("default_features"); df && df->IsBoolean())
                {
                    dep.m_DefaultFeatures = df->AsBoolean();
                }
                if (const auto* feats = d.Get("features"); feats && feats->IsArray())
                {
                    for (const auto& f : feats->Items())
                    {
                        if (f.IsString())
                        {
                            dep.m_Features.push_back(f.Text());
                        }
                    }
                }
                ver.m_Deps.push_back(std::move(dep));
            }
        }
        if (const auto* feats = obj.Get("features"); feats && feats->IsObject())
        {
            for (const auto& [k_Fk, k_Fv] : feats->Members())
            {
                if (!k_Fv.IsArray())
                {
                    continue;
                }
                auto& dst = ver.m_Features[k_Fk];
                for (const auto& item : k_Fv.Items())
                {
                    if (item.IsString())
                    {
                        dst.push_back(item.Text());
                    }
                }
            }
        }
        out.push_back(std::move(ver));
    }
    return out;
}

auto OriginMap() -> std::map<Fs::path, RegistryOrigin>&
{
    static std::map<Fs::path, RegistryOrigin> origins;
    return origins;
}

} // namespace

auto TryReadCachedSparseIndex(const RegistryConfig& cfg, const std::string& pkgName)
    -> std::expected<std::vector<RegistryIndexVersion>, Error>
{
    const auto k_CacheRoot = TryRegistryCacheRoot();
    if (!k_CacheRoot)
    {
        return std::unexpected(k_CacheRoot.error());
    }
    const auto k_Rel = TrySparseIndexRelpath(pkgName);
    if (!k_Rel)
    {
        return std::unexpected(k_Rel.error());
    }
    const Fs::path k_CacheFile = *k_CacheRoot / RegistryDirId(cfg.m_CanonicalUrl) / *k_Rel;
    std::error_code ec;
    if (!Fs::is_regular_file(k_CacheFile, ec))
    {
        return std::vector<RegistryIndexVersion>{};
    }
    const std::ifstream k_F(k_CacheFile, std::ios::binary);
    if (!k_F)
    {
        return std::vector<RegistryIndexVersion>{};
    }
    std::ostringstream ss;
    ss << k_F.rdbuf();
    return ParseSparseNdjson(ss.str(), pkgName);
}

auto TryFetchSparseIndex(const RegistryConfig& cfg, const std::string& pkgName, bool offline)
    -> std::expected<std::vector<RegistryIndexVersion>, Error>
{
    const auto k_RelRes = TrySparseIndexRelpath(pkgName);
    if (!k_RelRes)
    {
        return std::unexpected(k_RelRes.error());
    }
    const std::string& rel = *k_RelRes;
    const auto k_CacheRoot = TryRegistryCacheRoot();
    if (!k_CacheRoot)
    {
        return std::unexpected(k_CacheRoot.error());
    }
    const Fs::path k_CacheDir = *k_CacheRoot / RegistryDirId(cfg.m_CanonicalUrl);
    const Fs::path k_CacheFile = k_CacheDir / rel;
    Fs::path etagFile = k_CacheFile;
    etagFile += ".etag";

    std::error_code ec;
    const bool k_HasCache = Fs::is_regular_file(k_CacheFile, ec);
    if (offline)
    {
        if (!k_HasCache)
        {
            return RegError("PKG0002",
                            "registry index for '" + pkgName + "' is not cached and --offline was requested");
        }
        const std::ifstream k_F(k_CacheFile, std::ios::binary);
        std::ostringstream ss;
        ss << k_F.rdbuf();
        return ParseSparseNdjson(ss.str(), pkgName);
    }

    // `cfg.index_url` already ends with `/index`; rel starts with `index/`.
    const std::string k_SubRel = rel.starts_with("index/") ? rel.substr(6) : rel;
    const std::string k_Url = cfg.m_IndexUrl + "/" + k_SubRel;

    const auto k_ValidHttpHdrVal = [](std::string_view s)
    {
        return std::all_of(s.begin(), s.end(),
                           [](char c)
                           {
                               const auto k_B = static_cast<unsigned char>(c);
                               return k_B >= 0x20 && k_B != 0x7f;
                           });
    };

    std::vector<std::pair<std::string, std::string>> reqHeaders;
    if (k_HasCache && Fs::is_regular_file(etagFile, ec))
    {
        std::ifstream ef(etagFile, std::ios::binary);
        std::string etag;
        std::getline(ef, etag);
        etag = TrimCopy(etag);
        if (!etag.empty() && k_ValidHttpHdrVal(etag))
        {
            reqHeaders.emplace_back("If-None-Match", etag);
        }
    }

    const auto k_Resp = HttpRequest("GET", k_Url, reqHeaders, nullptr, size_t{4} * 1024 * 1024);
    if (!k_Resp)
    {
        return std::unexpected(k_Resp.error());
    }
    if (k_Resp->m_Status == 304)
    {
        if (!k_HasCache)
        {
            return RegError("PKG0002", "registry returned 304 Not Modified without cached index for '" + pkgName + "'");
        }
        const std::ifstream k_F(k_CacheFile, std::ios::binary);
        std::ostringstream ss;
        ss << k_F.rdbuf();
        return ParseSparseNdjson(ss.str(), pkgName);
    }
    if (k_Resp->m_Status == 404)
    {
        return RegError("PKG0002", "package '" + pkgName + "' not found in registry " + cfg.m_CanonicalUrl);
    }
    if (k_Resp->m_Status != 200)
    {
        return RegError("PKG0002", "failed to fetch registry index for '" + pkgName + "' (HTTP " +
                                       std::to_string(k_Resp->m_Status) + "): " + BodyErrorHint(*k_Resp));
    }

    const std::string k_BodyStr = JsonTextView(k_Resp->m_Body);
    auto parsed = ParseSparseNdjson(k_BodyStr, pkgName);
    if (!parsed)
    {
        return std::unexpected(parsed.error());
    }
    if (auto wrote = RegistryInternal::AtomicWriteText(k_CacheFile, k_BodyStr, false); !wrote)
    {
        return std::unexpected(wrote.error());
    }
    if (const auto k_Eit = k_Resp->m_Headers.find("etag");
        k_Eit != k_Resp->m_Headers.end() && !k_Eit->second.empty() && k_ValidHttpHdrVal(k_Eit->second))
    {
        if (auto wrote = RegistryInternal::AtomicWriteText(etagFile, k_Eit->second + "\n", false); !wrote)
        {
            return std::unexpected(wrote.error());
        }
    }
    else
    {
        Fs::remove(etagFile, ec);
    }
    return parsed;
}

auto TryRegistryCheckout(const RegistryConfig& cfg, const std::string& pkgName, const std::string& version,
                         const std::string& expectedArchiveSha256, const std::string& expectedTreeBlake3,
                         GitFetch fetch) -> std::expected<Fs::path, Error>
{
    if (!ValidRegistryPackageName(pkgName) || !ParseSemver(version) || !IsLowerHex64(expectedArchiveSha256) ||
        (!expectedTreeBlake3.empty() && !IsLowerHex64(expectedTreeBlake3)))
    {
        return RegError("PKG0007", "invalid registry package selector for " + Shown(pkgName));
    }

    const auto k_CacheRoot = TryRegistryCacheRoot();
    if (!k_CacheRoot)
    {
        return std::unexpected(k_CacheRoot.error());
    }
    const Fs::path k_RegCache = *k_CacheRoot / RegistryDirId(cfg.m_CanonicalUrl) / "src";
    const std::string k_DirName = pkgName + "-" + version + "-" + expectedArchiveSha256.substr(0, 12);
    const Fs::path k_FinalDir = k_RegCache / k_DirName;

    const auto k_CanonDir = [](const Fs::path& p)
    {
        std::error_code pec;
        Fs::path c = Fs::canonical(p, pec);
        if (!pec && !c.empty())
        {
            return c;
        }
        c = Fs::weakly_canonical(p, pec);
        return (!pec && !c.empty()) ? c : p;
    };

    std::error_code ec;
    if (Fs::is_directory(k_FinalDir, ec) && !Fs::is_symlink(k_FinalDir, ec))
    {
        const auto k_GotSum = TryTreeChecksum(k_FinalDir);
        if (!k_GotSum)
        {
            return std::unexpected(k_GotSum.error());
        }
        if (!expectedTreeBlake3.empty() && *k_GotSum != expectedTreeBlake3)
        {
            return RegError("PKG0007", "cached registry package '" + pkgName + "' (" + version +
                                           ") content does not match expected tree_checksum");
        }
        Fs::path outDir = k_CanonDir(k_FinalDir);
        OriginMap()[outDir] = RegistryOrigin{cfg.m_CanonicalUrl, pkgName, version, expectedArchiveSha256, *k_GotSum};
        return outDir;
    }

    if (fetch == GitFetch::Offline)
    {
        return RegError("PKG0002",
                        "registry package '" + pkgName + "' " + version + " is not cached and --offline was requested");
    }
    if (fetch == GitFetch::Unprepared)
    {
        return RegError("PKG0002",
                        "registry package '" + pkgName + "' " + version + " is not fetched yet; run `agni fetch`");
    }

    const std::string k_Url = cfg.m_DlUrl + "/" + pkgName + "/" + version + "/" + expectedArchiveSha256 + ".tar.gz";
    const auto k_Resp = HttpRequest("GET", k_Url, {}, nullptr, k_MaxRegistryArchiveBytes);
    if (!k_Resp)
    {
        return std::unexpected(k_Resp.error());
    }
    if (k_Resp->m_Status != 200)
    {
        return RegError("PKG0002", "failed to download registry archive for '" + pkgName + "' " + version + " (HTTP " +
                                       std::to_string(k_Resp->m_Status) + "): " + BodyErrorHint(*k_Resp));
    }

    const std::string k_BodyText(k_Resp->m_Body.begin(), k_Resp->m_Body.end());
    const std::string k_GotSha = Agni::Sha256Hex(k_BodyText);
    if (k_GotSha != expectedArchiveSha256)
    {
        return RegError("PKG0007", "archive_sha256 mismatch for '" + pkgName + "' " + version + ": expected " +
                                       expectedArchiveSha256 + ", got " + k_GotSha);
    }

    auto staging = TempDirGuard::Create(k_RegCache, "stage");
    if (!staging)
    {
        return std::unexpected(staging.error());
    }
    if (auto unpacked = TryUnpackVerifiedTarGz(k_Resp->m_Body, staging->m_Dir); !unpacked)
    {
        return std::unexpected(unpacked.error());
    }
    const auto k_GotTree = TryTreeChecksum(staging->m_Dir);
    if (!k_GotTree)
    {
        return std::unexpected(k_GotTree.error());
    }
    if (!expectedTreeBlake3.empty() && *k_GotTree != expectedTreeBlake3)
    {
        return RegError("PKG0007", "registry package '" + pkgName + "' " + version +
                                       " extracted tree checksum mismatch: expected " + expectedTreeBlake3 + ", got " +
                                       *k_GotTree);
    }

    Fs::create_directories(k_RegCache, ec);
    Fs::rename(staging->m_Dir, k_FinalDir, ec);
    if (ec)
    {
        if (Fs::is_directory(k_FinalDir, ec) && !Fs::is_symlink(k_FinalDir, ec))
        {
            const auto k_ExistingTree = TryTreeChecksum(k_FinalDir);
            if (!k_ExistingTree)
            {
                return std::unexpected(k_ExistingTree.error());
            }
            if (!expectedTreeBlake3.empty() && *k_ExistingTree != expectedTreeBlake3)
            {
                return RegError("PKG0007", "cached registry package tree mismatch");
            }
        }
        else
        {
            return RegError("PKG0002", "cannot commit staged registry package to " + k_FinalDir.string());
        }
    }
    else
    {
        staging->m_Dir.clear();
    }

    Fs::path outDir = k_CanonDir(k_FinalDir);
    OriginMap()[outDir] = RegistryOrigin{cfg.m_CanonicalUrl, pkgName, version, expectedArchiveSha256, *k_GotTree};
    return outDir;
}

auto FindRegistryOrigin(const Fs::path& root) -> const RegistryOrigin*
{
    if (const auto k_It = OriginMap().find(root); k_It != OriginMap().end())
    {
        return &k_It->second;
    }
    std::error_code ec;
    const Fs::path k_Canon = Fs::canonical(root, ec);
    if (!ec && !k_Canon.empty())
    {
        if (const auto k_It = OriginMap().find(k_Canon); k_It != OriginMap().end())
        {
            return &k_It->second;
        }
    }
    return nullptr;
}

} // namespace Agni::Project
