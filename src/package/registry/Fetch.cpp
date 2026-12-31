#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "RegistrySource.hpp"

#include "DiagnosticRender.hpp"
#include "package/Error.hpp"
#include "protocol/Json.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace Agni::Project
{
struct RegistryMemoState
{
    std::map<std::tuple<std::string, std::string, std::string, std::string, std::string>, std::filesystem::path>
        m_VerifiedCheckouts;
    std::map<std::pair<std::string, std::string>, std::vector<RegistryIndexVersion>> m_SparseIndexes;
};

namespace Fs = std::filesystem;
namespace
{

using RegistryInternal::BodyErrorHint;
using RegistryInternal::HttpRequest;
using RegistryInternal::HydrateConfigJson;
using RegistryInternal::IsLowerHex64;
using RegistryInternal::JsonTextView;
using RegistryInternal::ParseCacheControlMaxAge;
using RegistryInternal::RegError;
using RegistryInternal::RegistryDirId;
using RegistryInternal::Shown;
using RegistryInternal::TempDirGuard;
using RegistryInternal::TrimCopy;

constexpr int64_t k_DefaultSparseMaxAgeSec = 0;

auto ActiveMemoSlot() -> RegistryMemoState*&
{
    static thread_local RegistryMemoState* activeMemo = nullptr;
    return activeMemo;
}

struct SparseMeta
{
    int64_t m_FetchedAt = 0;
    int64_t m_MaxAge = 0;
};

auto NowUnixSeconds() -> int64_t
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

auto ParseInt64(std::string_view sv) -> std::optional<int64_t>
{
    const std::string k_Trimmed = TrimCopy(sv);
    if (k_Trimmed.empty())
    {
        return std::nullopt;
    }
    int64_t val = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(k_Trimmed.data(), k_Trimmed.data() + k_Trimmed.size(), val);
    if (k_Ec != std::errc{} || k_Ptr != k_Trimmed.data() + k_Trimmed.size())
    {
        return std::nullopt;
    }
    return val;
}

auto ReadSparseMeta(const Fs::path& metaFile) -> std::optional<SparseMeta>
{
    std::error_code ec;
    if (!Fs::is_regular_file(metaFile, ec))
    {
        return std::nullopt;
    }
    std::ifstream in(metaFile, std::ios::binary);
    if (!in)
    {
        return std::nullopt;
    }
    SparseMeta meta;
    bool hasFetched = false;
    bool hasMaxAge = false;
    std::string line;
    while (std::getline(in, line))
    {
        const auto k_Eq = line.find('=');
        if (k_Eq == std::string::npos)
        {
            continue;
        }
        const std::string k_Key = TrimCopy(std::string_view(line).substr(0, k_Eq));
        const std::string_view k_Val = std::string_view(line).substr(k_Eq + 1);
        if (k_Key == "fetched_at")
        {
            if (const auto k_V = ParseInt64(k_Val))
            {
                meta.m_FetchedAt = *k_V;
                hasFetched = true;
            }
        }
        else if (k_Key == "max_age")
        {
            if (const auto k_V = ParseInt64(k_Val))
            {
                meta.m_MaxAge = std::max<int64_t>(0, *k_V);
                hasMaxAge = true;
            }
        }
    }
    if (!hasFetched || !hasMaxAge)
    {
        return std::nullopt;
    }
    return meta;
}

void WriteSparseMeta(const Fs::path& metaFile, int64_t fetchedAt, int64_t maxAge)
{
    const std::string k_Text =
        "fetched_at=" + std::to_string(fetchedAt) + "\nmax_age=" + std::to_string(std::max<int64_t>(0, maxAge)) + "\n";
    if (!RegistryInternal::AtomicWriteText(metaFile, k_Text, false))
    {
    }
}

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

// Separate manifest resolutions can verify the same checkout concurrently.
// Keep filesystem work outside the lock. Readers own an immutable origin
// even when a later verification of this path publishes a replacement.
struct Origins
{
    std::mutex m_Mutex;
    std::map<Fs::path, std::shared_ptr<const RegistryOrigin>> m_Entries;
};
auto OriginMap() -> Origins&
{
    static Origins origins;
    return origins;
}

auto LookupOrigin(const Fs::path& path) -> std::shared_ptr<const RegistryOrigin>
{
    auto& origins = OriginMap();
    const std::lock_guard k_Guard(origins.m_Mutex);
    const auto k_It = origins.m_Entries.find(path);
    return k_It == origins.m_Entries.end() ? nullptr : k_It->second;
}

void PublishOrigin(const Fs::path& path, RegistryOrigin origin)
{
    auto value = std::make_shared<const RegistryOrigin>(std::move(origin));
    auto& origins = OriginMap();
    const std::lock_guard k_Guard(origins.m_Mutex);
    origins.m_Entries.insert_or_assign(path, std::move(value));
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
    const auto k_MemoKey = std::pair{cfg.m_CanonicalUrl, pkgName};
    if (RegistryMemoState* activeMemo = ActiveMemoSlot())
    {
        if (const auto k_Mit = activeMemo->m_SparseIndexes.find(k_MemoKey); k_Mit != activeMemo->m_SparseIndexes.end())
        {
            return k_Mit->second;
        }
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
    Fs::path metaFile = k_CacheFile;
    metaFile += ".meta";

    std::error_code ec;
    const bool k_HasCache = Fs::is_regular_file(k_CacheFile, ec);
    const auto k_LoadCached = [&]() -> std::expected<std::vector<RegistryIndexVersion>, Error>
    {
        const std::ifstream k_F(k_CacheFile, std::ios::binary);
        if (!k_F)
        {
            return RegError("PKG0002", "cannot read cached registry index for '" + pkgName + "'");
        }
        std::ostringstream ss;
        ss << k_F.rdbuf();
        auto parsed = ParseSparseNdjson(ss.str(), pkgName);
        if (parsed && ActiveMemoSlot() != nullptr)
        {
            ActiveMemoSlot()->m_SparseIndexes[k_MemoKey] = *parsed;
        }
        return parsed;
    };

    if (offline)
    {
        if (!k_HasCache)
        {
            return RegError("PKG0002",
                            "registry index for '" + pkgName + "' is not cached and --offline was requested");
        }
        return k_LoadCached();
    }

    // Serve fresh disk-cached sparse index without any network request.
    if (k_HasCache)
    {
        if (const auto k_Meta = ReadSparseMeta(metaFile))
        {
            const int64_t k_Now = NowUnixSeconds();
            if (k_Meta->m_FetchedAt >= 0 && k_Meta->m_MaxAge > 0 && k_Now >= k_Meta->m_FetchedAt &&
                (k_Now - k_Meta->m_FetchedAt) < k_Meta->m_MaxAge)
            {
                if (auto cached = k_LoadCached())
                {
                    return cached;
                }
            }
        }
    }

    RegistryConfig liveCfg = cfg;
    if (!liveCfg.m_ConfigHydrated && liveCfg.m_FillIndex)
    {
        if (auto ok = HydrateConfigJson(liveCfg, false, true, liveCfg.m_FillApi, liveCfg.m_FillIndex, liveCfg.m_FillDl);
            !ok)
        {
            if (ok.error().m_Code == "PKG0001")
            {
                return std::unexpected(ok.error());
            }
        }
        liveCfg.m_ConfigHydrated = true;
    }

    // `cfg.index_url` already ends with `/index`; rel starts with `index/`.
    const std::string k_SubRel = rel.starts_with("index/") ? rel.substr(6) : rel;
    const std::string k_Url = liveCfg.m_IndexUrl + "/" + k_SubRel;

    const auto k_ValidHttpHdrVal = [](std::string_view s)
    {
        return std::all_of(s.begin(), s.end(),
                           [](char c)
                           {
                               const auto k_B = static_cast<unsigned char>(c);
                               return k_B >= 0x20 && k_B <= 0x7e;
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
        if (k_HasCache && k_Resp.error().m_Code != "PKG0001")
        {
            if (auto stale = k_LoadCached())
            {
                return stale;
            }
        }
        return std::unexpected(k_Resp.error());
    }
    if (k_Resp->m_Status == 304)
    {
        if (!k_HasCache)
        {
            return RegError("PKG0002", "registry returned 304 Not Modified without cached index for '" + pkgName + "'");
        }
        const int64_t k_MaxAge =
            std::max<int64_t>(0, ParseCacheControlMaxAge(k_Resp->m_Headers).value_or(k_DefaultSparseMaxAgeSec));
        WriteSparseMeta(metaFile, NowUnixSeconds(), k_MaxAge);
        if (const auto k_Eit = k_Resp->m_Headers.find("etag");
            k_Eit != k_Resp->m_Headers.end() && !k_Eit->second.empty() && k_ValidHttpHdrVal(k_Eit->second))
        {
            if (!RegistryInternal::AtomicWriteText(etagFile, k_Eit->second + "\n", false))
            {
            }
        }
        return k_LoadCached();
    }
    if (k_Resp->m_Status >= 500 && k_Resp->m_Status < 600 && k_HasCache)
    {
        if (auto stale = k_LoadCached())
        {
            return stale;
        }
    }
    if (k_Resp->m_Status == 404)
    {
        return RegError("PKG0002", "package '" + pkgName + "' not found in registry " + liveCfg.m_CanonicalUrl);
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
    const int64_t k_MaxAge =
        std::max<int64_t>(0, ParseCacheControlMaxAge(k_Resp->m_Headers).value_or(k_DefaultSparseMaxAgeSec));
    WriteSparseMeta(metaFile, NowUnixSeconds(), k_MaxAge);
    if (RegistryMemoState* activeMemo = ActiveMemoSlot())
    {
        activeMemo->m_SparseIndexes[k_MemoKey] = *parsed;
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

    const auto k_MemoKey = std::tuple{cfg.m_CanonicalUrl, pkgName, version, expectedArchiveSha256, expectedTreeBlake3};
    if (RegistryMemoState* activeMemo = ActiveMemoSlot())
    {
        if (const auto k_Mit = activeMemo->m_VerifiedCheckouts.find(k_MemoKey);
            k_Mit != activeMemo->m_VerifiedCheckouts.end() && LookupOrigin(k_Mit->second))
        {
            return k_Mit->second;
        }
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
        PublishOrigin(outDir, RegistryOrigin{cfg.m_CanonicalUrl, pkgName, version, expectedArchiveSha256, *k_GotSum});
        if (RegistryMemoState* activeMemo = ActiveMemoSlot())
        {
            activeMemo->m_VerifiedCheckouts[k_MemoKey] = outDir;
        }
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

    RegistryConfig liveCfg = cfg;
    if (!liveCfg.m_ConfigHydrated && liveCfg.m_FillDl)
    {
        if (auto ok = HydrateConfigJson(liveCfg, false, true, liveCfg.m_FillApi, liveCfg.m_FillIndex, liveCfg.m_FillDl);
            !ok)
        {
            return std::unexpected(ok.error());
        }
        liveCfg.m_ConfigHydrated = true;
    }

    const std::string k_Url = liveCfg.m_DlUrl + "/" + pkgName + "/" + version + "/" + expectedArchiveSha256 + ".tar.gz";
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
    PublishOrigin(outDir, RegistryOrigin{cfg.m_CanonicalUrl, pkgName, version, expectedArchiveSha256, *k_GotTree});
    if (RegistryMemoState* activeMemo = ActiveMemoSlot())
    {
        activeMemo->m_VerifiedCheckouts[k_MemoKey] = outDir;
    }
    return outDir;
}

ScopedRegistryMemo::ScopedRegistryMemo() : m_Prev(ActiveMemoSlot()), m_Owned(std::make_unique<RegistryMemoState>())
{
    ActiveMemoSlot() = m_Owned.get();
}

ScopedRegistryMemo::~ScopedRegistryMemo()
{
    ActiveMemoSlot() = m_Prev;
}

auto FindRegistryOrigin(const Fs::path& root) -> std::shared_ptr<const RegistryOrigin>
{
    if (auto found = LookupOrigin(root))
    {
        return found;
    }
    std::error_code ec;
    const Fs::path k_Canon = Fs::canonical(root, ec);
    return ec || k_Canon.empty() ? nullptr : LookupOrigin(k_Canon);
}

} // namespace Agni::Project
