#include "package/ResolveFresh.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "GitSource.hpp"
#include "package/DependencyChoice.hpp"
#include "package/Diagnostic.hpp"
#include "package/GraphChecks.hpp"
#include "package/Manifest.hpp"
#include "package/ManifestSection.hpp"
#include "package/PackageGraph.hpp"
#include "package/Paths.hpp"
#include "package/Pins.hpp"
#include "RegistrySource.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project::Internal
{
namespace Fs = std::filesystem;
namespace
{

struct GitRepoCache
{
    explicit GitRepoCache(GitFetch fetch) : k_GitFetch(fetch)
    {
    }
    const GitFetch k_GitFetch;
    std::map<std::pair<std::string, std::string>, std::string> m_Tags;
    std::map<std::pair<std::string, std::string>, std::string> m_Branches;
    std::map<std::string, std::vector<GitTagRef>> m_TagLists;
    std::map<std::pair<std::string, std::string>, std::string> m_ShortRevs;
    auto ResolveTag(const std::string& url, const std::string& tag) -> std::expected<std::string, Error>
    {
        const auto k_Key = std::pair{url, tag};
        if (const auto k_It = m_Tags.find(k_Key); k_It != m_Tags.end())
        {
            return k_It->second;
        }
        auto resolved = TryGitResolveTag(url, tag, k_GitFetch);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        return m_Tags.emplace(k_Key, std::move(*resolved)).first->second;
    }
    auto ResolveBranch(const std::string& url, const std::string& branch) -> std::expected<std::string, Error>
    {
        const auto k_Key = std::pair{url, branch};
        if (const auto k_It = m_Branches.find(k_Key); k_It != m_Branches.end())
        {
            return k_It->second;
        }
        auto resolved = TryGitResolveBranch(url, branch, k_GitFetch);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        return m_Branches.emplace(k_Key, std::move(*resolved)).first->second;
    }
    auto ListTags(const std::string& url) -> std::expected<const std::vector<GitTagRef>*, Error>
    {
        if (const auto k_It = m_TagLists.find(url); k_It != m_TagLists.end())
        {
            return &k_It->second;
        }
        auto listed = TryGitListTags(url, k_GitFetch);
        if (!listed)
        {
            return std::unexpected(listed.error());
        }
        return &m_TagLists.emplace(url, std::move(*listed)).first->second;
    }
    auto ResolveShortRev(const std::string& url, const std::string& revSpec) -> std::expected<std::string, Error>
    {
        const auto k_Key = std::pair{url, revSpec};
        if (const auto k_It = m_ShortRevs.find(k_Key); k_It != m_ShortRevs.end())
        {
            return k_It->second;
        }
        auto resolved = TryGitResolveShortRev(url, revSpec, k_GitFetch);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        return m_ShortRevs.emplace(k_Key, std::move(*resolved)).first->second;
    }
};

auto DescribeGitConstraint(const GitDepSpec& spec) -> std::string
{
    if (!spec.m_Rev.empty())
    {
        return "rev '" + spec.m_Rev + "'";
    }
    if (!spec.m_Tag.empty())
    {
        return "tag '" + spec.m_Tag + "'";
    }
    if (!spec.m_Branch.empty())
    {
        return "branch '" + spec.m_Branch + "'";
    }
    return "version '" + spec.m_Version + "'";
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

// `entries` (D-B20 workspaces): the member roots, walked in order into one
// graph (default: just `root`); `replaced` is the package whose manifest
// `replacement` stands for (default `root`).
auto ResolveFreshGraph(GitFetch gitFetch, const Fs::path& root, const toml::table* replacement,
                       const std::vector<Fs::path>& entries, const Fs::path& replaced, const Fs::path& logicalRoot,
                       const std::vector<Fs::path>& logicalEntries,
                       const std::map<std::pair<std::string, std::string>, GitKeepPin>* keptPins,
                       const std::map<std::pair<std::string, std::string>, RegistryKeepPin>* keptRegPins)
    -> std::expected<Graph, Error>
{
    struct RecordedConstraint
    {
        Fs::path m_RequirerRoot;
        std::string m_Requirer;
        std::string m_Alias;
        GitDepSpec m_Spec;
        auto operator==(const RecordedConstraint& other) const -> bool
        {
            return m_RequirerRoot == other.m_RequirerRoot && m_Requirer == other.m_Requirer &&
                   m_Alias == other.m_Alias && m_Spec.m_Url == other.m_Spec.m_Url &&
                   m_Spec.m_Rev == other.m_Spec.m_Rev && m_Spec.m_Tag == other.m_Spec.m_Tag &&
                   m_Spec.m_Branch == other.m_Spec.m_Branch && m_Spec.m_Version == other.m_Spec.m_Version &&
                   m_Spec.m_Subdir == other.m_Spec.m_Subdir && m_Spec.m_Package == other.m_Spec.m_Package;
        }
    };
    struct GroupState
    {
        std::vector<RecordedConstraint> m_Constraints;
        std::string m_ChosenRev;
        std::string m_ChosenTag;
        std::optional<GitKeepPin> m_KeptPin;
    };
    struct RegConstraint
    {
        Fs::path m_RequirerRoot;
        std::string m_Requirer;
        std::string m_Alias;
        RegistryDepSpec m_Spec;
        auto operator==(const RegConstraint& other) const -> bool
        {
            return m_RequirerRoot == other.m_RequirerRoot && m_Requirer == other.m_Requirer &&
                   m_Alias == other.m_Alias && m_Spec.m_Registry == other.m_Spec.m_Registry &&
                   m_Spec.m_Package == other.m_Spec.m_Package && m_Spec.m_Version == other.m_Spec.m_Version;
        }
    };
    struct RegGroupState
    {
        RegistryConfig m_Cfg;
        std::vector<RegConstraint> m_Constraints;
        std::string m_ChosenVersion;
        std::string m_ChosenArchiveSha256;
        std::string m_ChosenTreeBlake3;
        std::optional<RegistryKeepPin> m_KeptPin;
    };
    const ScopedRegistryMemo k_RegMemo;
    std::map<std::string, RegistryConfig> regCfgCache;
    const auto k_ResolveRegCfg = [&](const std::string& reg) -> std::expected<const RegistryConfig*, Error>
    {
        if (const auto k_It = regCfgCache.find(reg); k_It != regCfgCache.end())
        {
            return &k_It->second;
        }
        auto resolved = TryResolveRegistryConfig(root, reg, gitFetch == GitFetch::Offline, false);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        return &regCfgCache.emplace(reg, std::move(*resolved)).first->second;
    };
    std::map<std::pair<std::string, std::string>, std::vector<RegistryIndexVersion>> regIndexCache;
    std::map<std::pair<std::string, std::string>, RegGroupState> regGroups;
    const auto k_ListRegVersions =
        [&](const RegistryConfig& cfg,
            const std::string& pkgName) -> std::expected<const std::vector<RegistryIndexVersion>*, Error>
    {
        const auto k_Key = std::pair{cfg.m_CanonicalUrl, pkgName};
        if (const auto k_It = regIndexCache.find(k_Key); k_It != regIndexCache.end())
        {
            return &k_It->second;
        }
        auto fetched = TryFetchSparseIndex(cfg, pkgName, gitFetch != GitFetch::Allowed);
        if (!fetched)
        {
            return std::unexpected(fetched.error());
        }
        return &regIndexCache.emplace(k_Key, std::move(*fetched)).first->second;
    };
    const auto k_TryKeptRegPin = [](RegGroupState& rg) -> bool
    {
        if (!rg.m_KeptPin)
        {
            return false;
        }
        const auto k_Sv = ParseSemver(rg.m_KeptPin->m_Version);
        if (!k_Sv)
        {
            rg.m_KeptPin.reset();
            return false;
        }
        for (const auto& c : rg.m_Constraints)
        {
            if (!SemverReqMatches(*k_Sv, c.m_Spec.m_Version))
            {
                rg.m_KeptPin.reset();
                return false;
            }
        }
        rg.m_ChosenVersion = rg.m_KeptPin->m_Version;
        rg.m_ChosenArchiveSha256 = rg.m_KeptPin->m_ArchiveSha256;
        rg.m_ChosenTreeBlake3 = rg.m_KeptPin->m_Checksum;
        return true;
    };
    const auto k_ResolveRegGroup = [&](const std::string& pkgName, RegGroupState& rg) -> std::expected<void, Error>
    {
        const auto k_VersionsRes = k_ListRegVersions(rg.m_Cfg, pkgName);
        if (!k_VersionsRes)
        {
            return std::unexpected(k_VersionsRes.error());
        }
        const auto& versions = **k_VersionsRes;
        const RegistryIndexVersion* best = nullptr;
        std::optional<SemVer> bestSv;
        for (const auto& v : versions)
        {
            if (v.m_Yanked)
            {
                continue;
            }
            const auto k_Sv = ParseSemver(v.m_Vers);
            if (!k_Sv)
            {
                continue;
            }
            bool ok = true;
            for (const auto& c : rg.m_Constraints)
            {
                if (!SemverReqMatches(*k_Sv, c.m_Spec.m_Version))
                {
                    ok = false;
                    break;
                }
            }
            if (ok && (!bestSv || *k_Sv > *bestSv))
            {
                best = &v;
                bestSv = *k_Sv;
            }
        }
        if (!best)
        {
            if (rg.m_Constraints.size() == 1)
            {
                return PackageError("PKG0002", "no version of registry package '" + pkgName + "' matches '" +
                                                   rg.m_Constraints[0].m_Spec.m_Version + "' (requested by '" +
                                                   rg.m_Constraints[0].m_Requirer + "')");
            }
            for (size_t i = 1; i < rg.m_Constraints.size(); ++i)
            {
                for (size_t j = 0; j < i; ++j)
                {
                    const bool k_PairOk =
                        std::any_of(versions.begin(), versions.end(),
                                    [&](const auto& v)
                                    {
                                        if (v.m_Yanked)
                                        {
                                            return false;
                                        }
                                        const auto k_Sv = ParseSemver(v.m_Vers);
                                        return k_Sv && SemverReqMatches(*k_Sv, rg.m_Constraints[j].m_Spec.m_Version) &&
                                               SemverReqMatches(*k_Sv, rg.m_Constraints[i].m_Spec.m_Version);
                                    });
                    if (!k_PairOk)
                    {
                        return PackageError("PKG0001", "conflicting version requirements for registry package '" +
                                                           pkgName + "': package '" + rg.m_Constraints[j].m_Requirer +
                                                           "' (version '" + rg.m_Constraints[j].m_Spec.m_Version +
                                                           "') and package '" + rg.m_Constraints[i].m_Requirer +
                                                           "' (version '" + rg.m_Constraints[i].m_Spec.m_Version +
                                                           "')");
                    }
                }
            }
            return PackageError("PKG0001", "conflicting version requirements for registry package '" + pkgName + "'");
        }
        rg.m_ChosenVersion = best->m_Vers;
        rg.m_ChosenArchiveSha256 = best->m_Cksum;
        rg.m_ChosenTreeBlake3 = best->m_TreeBlake3;
        return {};
    };
    GitRepoCache repoCache(gitFetch);
    std::map<std::pair<std::string, std::string>, GroupState> groups;
    std::map<std::pair<std::string, std::string>, std::pair<std::string, std::string>> unifiedKeys;
    const auto k_CanonicalKey = [&](const std::string& url, const std::string& target)
    {
        std::pair<std::string, std::string> cur{url, target};
        for (auto it = unifiedKeys.find(cur); it != unifiedKeys.end() && it->second != cur; it = unifiedKeys.find(cur))
        {
            cur = it->second;
        }
        return cur;
    };
    const auto k_RawKeyOf = [](const GitDepSpec& spec) -> std::pair<std::string, std::string>
    {
        if (!spec.m_Subdir.empty())
        {
            return {spec.m_Url, "subdir:" + spec.m_Subdir};
        }
        if (!spec.m_Package.empty())
        {
            return {spec.m_Url, "pkg:" + spec.m_Package};
        }
        return {spec.m_Url, ""};
    };
    const auto k_ResolveGroup = [&](const std::string& url, GroupState& group) -> std::expected<void, Error>
    {
        const RecordedConstraint* pinnedBy = nullptr;
        std::string fixedRev;
        std::string fixedTag;
        for (const auto& c : group.m_Constraints)
        {
            if (!c.m_Spec.m_Version.empty())
            {
                continue;
            }
            std::string rev;
            std::string tag;
            if (!c.m_Spec.m_Rev.empty())
            {
                auto r = repoCache.ResolveShortRev(url, c.m_Spec.m_Rev);
                if (!r)
                {
                    return std::unexpected(r.error());
                }
                rev = std::move(*r);
            }
            else if (!c.m_Spec.m_Tag.empty())
            {
                auto r = repoCache.ResolveTag(url, c.m_Spec.m_Tag);
                if (!r)
                {
                    return std::unexpected(r.error());
                }
                rev = std::move(*r);
                tag = c.m_Spec.m_Tag;
            }
            else
            {
                auto r = repoCache.ResolveBranch(url, c.m_Spec.m_Branch);
                if (!r)
                {
                    return std::unexpected(r.error());
                }
                rev = std::move(*r);
            }
            if (!pinnedBy)
            {
                pinnedBy = &c;
                fixedRev = rev;
                fixedTag = tag;
            }
            else if (rev != fixedRev)
            {
                std::string msg = "conflicting git dependency for ";
                msg += url;
                msg += ": package '";
                msg += pinnedBy->m_Requirer;
                msg += "' (requires ";
                msg += DescribeGitConstraint(pinnedBy->m_Spec);
                msg += ") and package '";
                msg += c.m_Requirer;
                msg += "' (requires ";
                msg += DescribeGitConstraint(c.m_Spec);
                msg += ") resolve to different commits (";
                msg += fixedRev;
                msg += " vs ";
                msg += rev;
                msg += ')';
                return PackageError("PKG0001", msg);
            }
            else if (fixedTag.empty() && !tag.empty())
            {
                fixedTag = tag;
            }
        }
        if (pinnedBy)
        {
            std::vector<std::string> versionReqs;
            std::string pkgName;
            std::string subdirName;
            for (const auto& c : group.m_Constraints)
            {
                if (pkgName.empty() && !c.m_Spec.m_Package.empty())
                {
                    pkgName = c.m_Spec.m_Package;
                }
                if (subdirName.empty() && !c.m_Spec.m_Subdir.empty())
                {
                    subdirName = std::string(GitSubdirBasename(c.m_Spec.m_Subdir));
                }
                if (!c.m_Spec.m_Version.empty())
                {
                    versionReqs.push_back(c.m_Spec.m_Version);
                }
            }
            std::string versionTag;
            if (!versionReqs.empty())
            {
                const auto k_TagsRes = repoCache.ListTags(url);
                if (!k_TagsRes)
                {
                    return std::unexpected(k_TagsRes.error());
                }
                const auto& tags = **k_TagsRes;
                std::string effectivePkg = pkgName;
                bool usePkgOnly = !pkgName.empty() && HasPackageSemverTags(tags, pkgName);
                if (pkgName.empty() && !subdirName.empty())
                {
                    const bool k_SubMatch =
                        (!fixedTag.empty() && TagMatchesSemverReqs(fixedTag, versionReqs, subdirName, true)) ||
                        std::any_of(tags.begin(), tags.end(),
                                    [&](const GitTagRef& item)
                                    {
                                        return TagMatchesSemverReqs(item.m_Tag, versionReqs, subdirName, true);
                                    });
                    if (k_SubMatch)
                    {
                        effectivePkg = subdirName;
                        usePkgOnly = true;
                    }
                }
                if (!fixedTag.empty() && TagMatchesSemverReqs(fixedTag, versionReqs, effectivePkg, usePkgOnly))
                {
                    versionTag = fixedTag;
                }
                else
                {
                    for (const auto& item : tags)
                    {
                        if (item.m_Rev == fixedRev &&
                            TagMatchesSemverReqs(item.m_Tag, versionReqs, effectivePkg, usePkgOnly))
                        {
                            versionTag = item.m_Tag;
                            break;
                        }
                    }
                    if (versionTag.empty())
                    {
                        const RecordedConstraint* bad = nullptr;
                        for (const auto& c : group.m_Constraints)
                        {
                            if (c.m_Spec.m_Version.empty())
                            {
                                continue;
                            }
                            const bool k_Ok =
                                (!fixedTag.empty() &&
                                 TagMatchesSemverReqs(fixedTag, {c.m_Spec.m_Version}, effectivePkg, usePkgOnly)) ||
                                std::any_of(tags.begin(), tags.end(),
                                            [&](const GitTagRef& item)
                                            {
                                                return item.m_Rev == fixedRev &&
                                                       TagMatchesSemverReqs(item.m_Tag, {c.m_Spec.m_Version},
                                                                            effectivePkg, usePkgOnly);
                                            });
                            if (!k_Ok)
                            {
                                bad = &c;
                                break;
                            }
                        }
                        if (!bad)
                        {
                            for (const auto& c : group.m_Constraints)
                            {
                                if (!c.m_Spec.m_Version.empty())
                                {
                                    bad = &c;
                                    break;
                                }
                            }
                        }
                        return PackageError(
                            "PKG0001", "conflicting git dependency for " + url + ": package '" + pinnedBy->m_Requirer +
                                           "' (requires " + DescribeGitConstraint(pinnedBy->m_Spec) +
                                           ") and package '" + bad->m_Requirer + "' (requires " +
                                           DescribeGitConstraint(bad->m_Spec) + ") cannot resolve to a single commit");
                    }
                }
            }
            group.m_ChosenRev = fixedRev;
            group.m_ChosenTag = versionTag;
            return {};
        }
        // Only version constraints in this group.
        std::vector<std::string> reqs;
        std::string pkgName;
        std::string subdirHint;
        for (const auto& c : group.m_Constraints)
        {
            reqs.push_back(c.m_Spec.m_Version);
            if (pkgName.empty() && !c.m_Spec.m_Package.empty())
            {
                pkgName = c.m_Spec.m_Package;
            }
            if (subdirHint.empty() && !c.m_Spec.m_Subdir.empty())
            {
                subdirHint = c.m_Spec.m_Subdir;
            }
        }
        const auto k_TagsRes = repoCache.ListTags(url);
        if (!k_TagsRes)
        {
            return std::unexpected(k_TagsRes.error());
        }
        const auto& tags = **k_TagsRes;
        const auto k_Picked = SelectSemverTag(tags, reqs, pkgName, subdirHint);
        if (!k_Picked)
        {
            if (group.m_Constraints.size() == 1)
            {
                return PackageError("PKG0002", "no tag in " + url + " matches version requirement '" + reqs[0] +
                                                   "' (requested by package '" + group.m_Constraints[0].m_Requirer +
                                                   "')");
            }
            for (size_t i = 1; i < group.m_Constraints.size(); ++i)
            {
                const std::vector<std::string> k_Prefix(reqs.begin(), reqs.begin() + static_cast<std::ptrdiff_t>(i));
                if (SelectSemverTag(tags, k_Prefix, pkgName, subdirHint).has_value() &&
                    !SelectSemverTag(
                         tags,
                         std::vector<std::string>(reqs.begin(), reqs.begin() + static_cast<std::ptrdiff_t>(i + 1)),
                         pkgName, subdirHint)
                         .has_value())
                {
                    size_t conflictIdx = 0;
                    for (size_t j = 0; j < i; ++j)
                    {
                        if (!SelectSemverTag(tags, {reqs[j], reqs[i]}, pkgName, subdirHint).has_value())
                        {
                            conflictIdx = j;
                            break;
                        }
                    }
                    return PackageError("PKG0001", "conflicting version requirements for git dependency " + url +
                                                       ": package '" + group.m_Constraints[conflictIdx].m_Requirer +
                                                       "' (" +
                                                       DescribeGitConstraint(group.m_Constraints[conflictIdx].m_Spec) +
                                                       ") and package '" + group.m_Constraints[i].m_Requirer + "' (" +
                                                       DescribeGitConstraint(group.m_Constraints[i].m_Spec) + ")");
                }
            }
            return PackageError("PKG0001", "conflicting version requirements for git dependency " + url +
                                               ": package '" + group.m_Constraints.front().m_Requirer + "' (" +
                                               DescribeGitConstraint(group.m_Constraints.front().m_Spec) +
                                               ") and package '" + group.m_Constraints.back().m_Requirer + "' (" +
                                               DescribeGitConstraint(group.m_Constraints.back().m_Spec) + ")");
        }
        group.m_ChosenRev = k_Picked->m_Rev;
        group.m_ChosenTag = k_Picked->m_Tag;
        return {};
    };
    const auto k_MatchesKeptPin = [](const GitKeepPin& pin, const GitDepSpec& spec)
    {
        if (!spec.m_Rev.empty())
        {
            return pin.m_Rev.starts_with(spec.m_Rev);
        }
        if (!spec.m_Tag.empty())
        {
            return std::find(pin.m_Tags.begin(), pin.m_Tags.end(), spec.m_Tag) != pin.m_Tags.end();
        }
        if (!spec.m_Branch.empty())
        {
            return std::find(pin.m_Branches.begin(), pin.m_Branches.end(), spec.m_Branch) != pin.m_Branches.end();
        }
        if (!spec.m_Package.empty())
        {
            const bool k_PkgOnly = HasPackageSemverTags(pin.m_Tags, spec.m_Package);
            return std::any_of(pin.m_Tags.begin(), pin.m_Tags.end(),
                               [&](const std::string& t)
                               {
                                   return TagMatchesSemverReqs(t, {spec.m_Version}, spec.m_Package, k_PkgOnly);
                               });
        }
        const auto k_SubBase = GitSubdirBasename(spec.m_Subdir);
        if (!k_SubBase.empty() && std::any_of(pin.m_Tags.begin(), pin.m_Tags.end(),
                                              [&](const std::string& t)
                                              {
                                                  return TagMatchesSemverReqs(t, {spec.m_Version}, k_SubBase, true);
                                              }))
        {
            return true;
        }
        return std::any_of(pin.m_Tags.begin(), pin.m_Tags.end(),
                           [&](const std::string& t)
                           {
                               return TagMatchesSemverReqs(t, {spec.m_Version}, pin.m_Name, false);
                           });
    };
    const auto k_TryKeptPin = [&](GroupState& group) -> bool
    {
        if (!group.m_KeptPin)
        {
            return false;
        }
        std::vector<std::string> versionReqs;
        std::string pkgHint = group.m_KeptPin->m_Name;
        std::string subdirHint;
        bool hasPkgSelector = false;
        for (const auto& c : group.m_Constraints)
        {
            if (!k_MatchesKeptPin(*group.m_KeptPin, c.m_Spec))
            {
                group.m_KeptPin.reset();
                return false;
            }
            if (!c.m_Spec.m_Package.empty())
            {
                pkgHint = c.m_Spec.m_Package;
                hasPkgSelector = true;
            }
            if (subdirHint.empty() && !c.m_Spec.m_Subdir.empty())
            {
                subdirHint = std::string(GitSubdirBasename(c.m_Spec.m_Subdir));
            }
            if (!c.m_Spec.m_Version.empty())
            {
                versionReqs.push_back(c.m_Spec.m_Version);
            }
        }
        std::string versionTag;
        if (!versionReqs.empty())
        {
            const bool k_PkgOnly = HasPackageSemverTags(group.m_KeptPin->m_Tags, pkgHint);
            if (hasPkgSelector)
            {
                for (const auto& t : group.m_KeptPin->m_Tags)
                {
                    if (TagMatchesSemverReqs(t, versionReqs, pkgHint, k_PkgOnly))
                    {
                        versionTag = t;
                        break;
                    }
                }
            }
            else
            {
                if (!subdirHint.empty())
                {
                    for (const auto& t : group.m_KeptPin->m_Tags)
                    {
                        if (TagMatchesSemverReqs(t, versionReqs, subdirHint, true))
                        {
                            versionTag = t;
                            break;
                        }
                    }
                }
                if (versionTag.empty())
                {
                    for (const auto& t : group.m_KeptPin->m_Tags)
                    {
                        if (TagMatchesSemverReqs(t, versionReqs, "", false))
                        {
                            versionTag = t;
                            break;
                        }
                    }
                }
                if (versionTag.empty())
                {
                    for (const auto& t : group.m_KeptPin->m_Tags)
                    {
                        if (TagMatchesSemverReqs(t, versionReqs, pkgHint, k_PkgOnly))
                        {
                            versionTag = t;
                            break;
                        }
                    }
                }
            }
            if (versionTag.empty())
            {
                group.m_KeptPin.reset();
                return false;
            }
        }
        group.m_ChosenRev = group.m_KeptPin->m_Rev;
        group.m_ChosenTag = versionTag;
        return true;
    };
    const auto k_PruneInactiveConstraints = [&](const Graph& graph, const std::string& partialParentId,
                                                const Dependency* partialEdge,
                                                const Fs::path& partialChildRoot) -> std::expected<void, Error>
    {
        for (;;)
        {
            std::set<Fs::path> activeRoots;
            std::set<std::string> visited;
            std::vector<std::string> queue;
            if (!graph.m_Members.empty())
            {
                for (const auto& m : graph.m_Members)
                {
                    if (visited.insert(m).second)
                    {
                        queue.push_back(m);
                    }
                }
            }
            else if (!graph.m_Entry.empty())
            {
                visited.insert(graph.m_Entry);
                queue.push_back(graph.m_Entry);
            }
            const auto k_GitEdgeActive = [&](const Dependency& dep)
            {
                if (dep.m_IsRegistrySource)
                {
                    const auto k_RegIt = regGroups.find({dep.m_Registry, dep.m_RegistryPackage});
                    return k_RegIt != regGroups.end() && dep.m_ArchiveSha256 == k_RegIt->second.m_ChosenArchiveSha256;
                }
                if (!dep.m_IsGitSource)
                {
                    return true;
                }
                const GitDepSpec k_Spec{dep.m_Git,       dep.m_GitRevSpec,
                                        dep.m_GitTag,    dep.m_GitBranch,
                                        dep.m_Version,   dep.m_GitPackage.empty() ? dep.m_Subdir : std::string{},
                                        dep.m_GitPackage};
                const auto k_Raw = k_RawKeyOf(k_Spec);
                const auto k_Key = k_CanonicalKey(k_Raw.first, k_Raw.second);
                const auto k_GitIt = groups.find(k_Key);
                return k_GitIt != groups.end() && dep.m_Rev == k_GitIt->second.m_ChosenRev &&
                       (dep.m_Version.empty() || dep.m_ResolvedTag == k_GitIt->second.m_ChosenTag);
            };
            while (!queue.empty())
            {
                const auto k_PkgId = std::move(queue.back());
                queue.pop_back();
                const auto& pkg = graph.m_Packages.at(k_PkgId);
                activeRoots.insert(pkg.m_Root);
                for (const auto& [k_Alias, k_Dep] : pkg.m_Requirements)
                {
                    const auto k_DepIt = pkg.m_Dependencies.find(k_Alias);
                    if (k_DepIt == pkg.m_Dependencies.end() || !k_GitEdgeActive(k_Dep))
                    {
                        continue;
                    }
                    if (visited.insert(k_DepIt->second).second)
                    {
                        queue.push_back(k_DepIt->second);
                    }
                }
            }
            if (!partialChildRoot.empty() &&
                (partialParentId.empty() ||
                 (visited.contains(partialParentId) && (!partialEdge || k_GitEdgeActive(*partialEdge)))))
            {
                activeRoots.insert(partialChildRoot);
            }
            bool changedChoice = false;
            for (auto it = groups.begin(); it != groups.end();)
            {
                auto& group = it->second;
                const size_t k_Before = group.m_Constraints.size();
                group.m_Constraints.erase(std::remove_if(group.m_Constraints.begin(), group.m_Constraints.end(),
                                                         [&](const RecordedConstraint& rc)
                                                         {
                                                             return !activeRoots.contains(rc.m_RequirerRoot);
                                                         }),
                                          group.m_Constraints.end());
                if (group.m_Constraints.size() == k_Before)
                {
                    ++it;
                    continue;
                }
                if (group.m_Constraints.empty())
                {
                    it = groups.erase(it);
                    continue;
                }
                const std::string k_PrevRev = group.m_ChosenRev;
                const std::string k_PrevTag = group.m_ChosenTag;
                const std::string k_Url = group.m_Constraints.front().m_Spec.m_Url;
                group.m_ChosenRev.clear();
                group.m_ChosenTag.clear();
                group.m_KeptPin.reset();
                if (keptPins)
                {
                    const auto k_Raw = k_RawKeyOf(group.m_Constraints.front().m_Spec);
                    auto pin = keptPins->find(k_Raw);
                    if (pin == keptPins->end() && it->first != k_Raw)
                    {
                        pin = keptPins->find(it->first);
                    }
                    if (pin != keptPins->end())
                    {
                        group.m_KeptPin = pin->second;
                    }
                }
                if (!k_TryKeptPin(group))
                {
                    if (auto ok = k_ResolveGroup(k_Url, group); !ok)
                    {
                        return ok;
                    }
                }
                if (group.m_ChosenRev != k_PrevRev || group.m_ChosenTag != k_PrevTag)
                {
                    changedChoice = true;
                }
                ++it;
            }
            if (!changedChoice)
            {
                for (auto rit = regGroups.begin(); rit != regGroups.end();)
                {
                    auto& rg = rit->second;
                    const size_t k_Before = rg.m_Constraints.size();
                    rg.m_Constraints.erase(std::remove_if(rg.m_Constraints.begin(), rg.m_Constraints.end(),
                                                          [&](const RegConstraint& rc)
                                                          {
                                                              return !activeRoots.contains(rc.m_RequirerRoot);
                                                          }),
                                           rg.m_Constraints.end());
                    if (rg.m_Constraints.size() == k_Before)
                    {
                        ++rit;
                        continue;
                    }
                    if (rg.m_Constraints.empty())
                    {
                        rit = regGroups.erase(rit);
                        continue;
                    }
                    const std::string k_PrevSha = rg.m_ChosenArchiveSha256;
                    rg.m_ChosenVersion.clear();
                    rg.m_ChosenArchiveSha256.clear();
                    rg.m_ChosenTreeBlake3.clear();
                    rg.m_KeptPin.reset();
                    if (keptRegPins)
                    {
                        if (const auto k_Pin = keptRegPins->find(rit->first); k_Pin != keptRegPins->end())
                        {
                            rg.m_KeptPin = k_Pin->second;
                        }
                    }
                    if (!k_TryKeptRegPin(rg))
                    {
                        if (auto ok = k_ResolveRegGroup(rit->first.second, rg); !ok)
                        {
                            return ok;
                        }
                    }
                    if (rg.m_ChosenArchiveSha256 != k_PrevSha)
                    {
                        changedChoice = true;
                    }
                    ++rit;
                }
            }
            if (!changedChoice)
            {
                break;
            }
        }
        return {};
    };

    const auto& replacedRoot = replaced.empty() ? root : replaced;
    const std::vector<Fs::path> k_DefaultEntries{root};
    const std::vector<Fs::path> k_DefaultLogical{logicalRoot.empty() ? NormalizeLogical(root)
                                                                     : NormalizeLogical(logicalRoot)};
    const auto& entryRoots = entries.empty() ? k_DefaultEntries : entries;
    const auto& entryLogicals = entries.empty() ? k_DefaultLogical : logicalEntries;

    for (unsigned pass = 0; pass < 32; ++pass)
    {
        bool needRestart = false;
        Graph graph;
        graph.m_Root = root;
        graph.m_LogicalRoot = logicalRoot.empty() ? NormalizeLogical(root) : NormalizeLogical(logicalRoot);
        std::map<Fs::path, std::string> loaded;
        Fs::path currentRequirerRoot;
        std::string partialParentId;
        const Dependency* partialEdge = nullptr;
        Fs::path partialChildRoot;

        const GitResolverFn k_Resolver =
            [&](const std::string& requirerName, const std::string& alias,
                const GitDepSpec& spec) -> std::expected<std::optional<GitResolvedChoice>, Error>
        {
            if (needRestart)
            {
                return std::optional<GitResolvedChoice>{std::nullopt};
            }
            const auto k_Raw = k_RawKeyOf(spec);
            const auto k_Key = k_CanonicalKey(k_Raw.first, k_Raw.second);
            auto& group = groups[k_Key];
            const RecordedConstraint k_Rc{currentRequirerRoot, requirerName, alias, spec};
            if (group.m_ChosenRev.empty())
            {
                group.m_Constraints.push_back(k_Rc);
                if (keptPins)
                {
                    auto pin = keptPins->find(k_Raw);
                    if (pin == keptPins->end() && k_Key != k_Raw)
                    {
                        pin = keptPins->find(k_Key);
                    }
                    if (pin != keptPins->end())
                    {
                        group.m_KeptPin = pin->second;
                        if (k_TryKeptPin(group))
                        {
                            return std::optional<GitResolvedChoice>{
                                GitResolvedChoice{group.m_ChosenRev,
                                                  {},
                                                  false,
                                                  spec.m_Version.empty() ? std::string{} : group.m_ChosenTag}};
                        }
                    }
                }
                group.m_KeptPin.reset();
                if (auto ok = k_ResolveGroup(spec.m_Url, group); !ok)
                {
                    return std::unexpected(ok.error());
                }
                return std::optional<GitResolvedChoice>{GitResolvedChoice{
                    group.m_ChosenRev, {}, false, spec.m_Version.empty() ? std::string{} : group.m_ChosenTag}};
            }
            if (std::find(group.m_Constraints.begin(), group.m_Constraints.end(), k_Rc) == group.m_Constraints.end())
            {
                group.m_Constraints.push_back(k_Rc);
                const std::string k_PrevRev = group.m_ChosenRev;
                const std::string k_PrevTag = group.m_ChosenTag;
                if (!k_TryKeptPin(group))
                {
                    if (auto ok = k_ResolveGroup(spec.m_Url, group); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                }
                if (group.m_ChosenRev != k_PrevRev || group.m_ChosenTag != k_PrevTag)
                {
                    needRestart = true;
                    return std::optional<GitResolvedChoice>{std::nullopt};
                }
            }
            return std::optional<GitResolvedChoice>{GitResolvedChoice{
                group.m_ChosenRev, {}, false, spec.m_Version.empty() ? std::string{} : group.m_ChosenTag}};
        };

        const RegistryResolverFn k_RegResolver =
            [&](const std::string& requirerName, const std::string& alias,
                const RegistryDepSpec& spec) -> std::expected<std::optional<RegistryResolvedChoice>, Error>
        {
            if (needRestart)
            {
                return std::optional<RegistryResolvedChoice>{std::nullopt};
            }
            const auto k_Key = std::pair{spec.m_Registry, spec.m_Package};
            auto& rg = regGroups[k_Key];
            if (rg.m_Cfg.m_CanonicalUrl.empty())
            {
                auto cfg = k_ResolveRegCfg(spec.m_Registry);
                if (!cfg)
                {
                    return std::unexpected(cfg.error());
                }
                rg.m_Cfg = **cfg;
            }
            const RegConstraint k_Rc{currentRequirerRoot, requirerName, alias, spec};
            if (rg.m_ChosenArchiveSha256.empty())
            {
                rg.m_Constraints.push_back(k_Rc);
                if (keptRegPins)
                {
                    if (const auto k_Pin = keptRegPins->find(k_Key); k_Pin != keptRegPins->end())
                    {
                        rg.m_KeptPin = k_Pin->second;
                        if (k_TryKeptRegPin(rg))
                        {
                            return std::optional<RegistryResolvedChoice>{RegistryResolvedChoice{
                                rg.m_ChosenVersion, rg.m_ChosenArchiveSha256, rg.m_ChosenTreeBlake3, rg.m_Cfg}};
                        }
                    }
                }
                rg.m_KeptPin.reset();
                if (auto ok = k_ResolveRegGroup(spec.m_Package, rg); !ok)
                {
                    return std::unexpected(ok.error());
                }
                return std::optional<RegistryResolvedChoice>{RegistryResolvedChoice{
                    rg.m_ChosenVersion, rg.m_ChosenArchiveSha256, rg.m_ChosenTreeBlake3, rg.m_Cfg}};
            }
            if (std::find(rg.m_Constraints.begin(), rg.m_Constraints.end(), k_Rc) == rg.m_Constraints.end())
            {
                rg.m_Constraints.push_back(k_Rc);
                const std::string k_PrevSha = rg.m_ChosenArchiveSha256;
                if (!k_TryKeptRegPin(rg))
                {
                    if (auto ok = k_ResolveRegGroup(spec.m_Package, rg); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                }
                if (rg.m_ChosenArchiveSha256 != k_PrevSha)
                {
                    needRestart = true;
                    return std::optional<RegistryResolvedChoice>{std::nullopt};
                }
            }
            return std::optional<RegistryResolvedChoice>{
                RegistryResolvedChoice{rg.m_ChosenVersion, rg.m_ChosenArchiveSha256, rg.m_ChosenTreeBlake3, rg.m_Cfg}};
        };

        const auto k_Load = [&](const Fs::path& path,
                                const Fs::path& pkgLogical) -> std::expected<std::pair<std::string, bool>, Error>
        {
            std::error_code ec;
            const auto k_Canonical = Fs::canonical(path, ec);
            if (ec)
            {
                return PackageError("PKG0002", "cannot resolve directory: " + path.string());
            }
            if (loaded.contains(k_Canonical))
            {
                return std::pair{loaded.at(k_Canonical), false};
            }
            const auto k_EffLogical = pkgLogical.empty() ? NormalizeLogical(k_Canonical) : NormalizeLogical(pkgLogical);
            currentRequirerRoot = k_Canonical;
            std::shared_ptr<const ProjectInputs> extension;
            auto package = ReadPackage(gitFetch, k_Canonical, root, k_EffLogical, graph.m_LogicalRoot,
                                       k_Canonical == replacedRoot ? replacement : nullptr, &k_Resolver, true,
                                       &k_RegResolver, &extension);
            if (!package)
            {
                return std::unexpected(package.error());
            }
            if (needRestart)
            {
                partialChildRoot = k_Canonical;
                return std::pair{std::string{}, false};
            }
            if (const auto k_Reg = FindRegistryOrigin(k_Canonical))
            {
                if (package->m_Name != k_Reg->m_Package || package->m_Version != k_Reg->m_Version)
                {
                    return PackageError("PKG0007", "registry archive manifest identity mismatch: expected " +
                                                       k_Reg->m_Package + " " + k_Reg->m_Version + ", found " +
                                                       package->m_Name + " " + package->m_Version);
                }
            }
            const auto k_Id = package->m_Id;
            loaded[k_Canonical] = k_Id;
            if (!graph.m_Packages.emplace(k_Id, *package).second)
            {
                return PackageError("PKG0001", "distinct package sources produced a colliding identity; "
                                               "no aliasing is "
                                               "permitted");
            }
            if (extension)
            {
                graph.m_ProjectInputs.emplace(k_Id, std::move(extension));
            }
            return std::pair{k_Id, true};
        };
        using Requirement = std::pair<const std::string, Dependency>;
        const auto k_Link = [&](const std::string& id, const Requirement& edge,
                                const std::string& target) -> std::expected<void, Error>
        {
            const auto& [k_Alias, k_Requirement] = edge;
            if (k_Requirement.m_IsRegistrySource)
            {
                const auto& rg = regGroups.at({k_Requirement.m_Registry, k_Requirement.m_RegistryPackage});
                const auto& targetPkg = graph.m_Packages.at(target);
                if (targetPkg.m_Name != k_Requirement.m_RegistryPackage || targetPkg.m_Version != rg.m_ChosenVersion)
                {
                    return PackageError("PKG0007", "registry archive manifest identity mismatch: expected " +
                                                       k_Requirement.m_RegistryPackage + " " + rg.m_ChosenVersion +
                                                       ", found " + targetPkg.m_Name + " " + targetPkg.m_Version);
                }
            }
            if (k_Requirement.m_Git.empty() && !k_Requirement.m_IsRegistrySource && !k_Requirement.m_Version.empty() &&
                graph.m_Packages.at(target).m_Version != k_Requirement.m_Version)
            {
                return PackageError("PKG0006", "local dependency requires exact version " + k_Requirement.m_Version +
                                                   ": " + k_Requirement.m_Path.string());
            }
            graph.m_Packages.at(id).m_Dependencies.emplace(k_Alias, target);
            return {};
        };
        struct Frame
        {
            std::string m_Id;
            std::map<std::string, Dependency>::const_iterator m_Next;
        };
        std::vector<Frame> stack;
        for (size_t i = 0; i < entryRoots.size(); ++i)
        {
            const auto& member = entryRoots[i];
            const auto k_MemberLogical = i < entryLogicals.size() ? entryLogicals[i] : NormalizeLogical(member);
            const auto k_LoadedMember = k_Load(member, k_MemberLogical);
            if (!k_LoadedMember)
            {
                return std::unexpected(k_LoadedMember.error());
            }
            const auto& [k_Id, k_MemberFresh] = *k_LoadedMember;
            if (needRestart)
            {
                break;
            }
            if (!entries.empty())
            {
                graph.m_Members.push_back(k_Id);
            }
            if (graph.m_Entry.empty())
            {
                graph.m_Entry = k_Id;
            }
            if (k_MemberFresh)
            {
                stack.push_back({k_Id, graph.m_Packages.at(k_Id).m_Requirements.begin()});
            }
            while (!stack.empty())
            {
                auto& frame = stack.back();
                if (frame.m_Next == graph.m_Packages.at(frame.m_Id).m_Requirements.end())
                {
                    stack.pop_back();
                    continue;
                }
                const auto& edge = *frame.m_Next++;
                const auto k_LoadedTarget = k_Load(edge.second.m_Path, edge.second.m_LogicalPath);
                if (!k_LoadedTarget)
                {
                    return std::unexpected(k_LoadedTarget.error());
                }
                const auto& [k_Target, k_Fresh] = *k_LoadedTarget;
                if (needRestart)
                {
                    partialParentId = frame.m_Id;
                    partialEdge = &edge.second;
                    break;
                }
                if (auto ok = k_Link(frame.m_Id, edge, k_Target); !ok)
                {
                    return std::unexpected(ok.error());
                }
                if (k_Fresh)
                {
                    stack.push_back({k_Target, graph.m_Packages.at(k_Target).m_Requirements.begin()});
                }
            }
            if (needRestart)
            {
                break;
            }
        }
        if (needRestart)
        {
            if (auto ok = k_PruneInactiveConstraints(graph, partialParentId, partialEdge, partialChildRoot); !ok)
            {
                return std::unexpected(ok.error());
            }
            continue;
        }
        // Phase 1: unify distinct selector forms (e.g., `subdir = "packages/weft"`
        // vs `package = "weft"`) across all non-nested git edges sharing `(git,
        // actual_subdir)` before checking nested checkout path dependencies or
        // final commit equality.
        const auto k_SpecOfDep = [](const Dependency& dep)
        {
            GitDepSpec spec{dep.m_Git,       dep.m_GitRevSpec, dep.m_GitTag,
                            dep.m_GitBranch, dep.m_Version,    dep.m_GitPackage.empty() ? dep.m_Subdir : std::string{},
                            dep.m_GitPackage};
            if (!dep.m_IsGitSource)
            {
                spec.m_Rev = dep.m_Rev;
            }
            return spec;
        };
        struct NonNestedRef
        {
            std::pair<std::string, std::string> m_Key;
            std::string m_Rev;
            std::string m_ResolvedTag;
        };
        std::map<std::pair<std::string, std::string>, NonNestedRef> nonNestedByActual;
        for (const auto& [k_PkgId, k_Pkg] : graph.m_Packages)
        {
            (void)k_PkgId;
            for (const auto& [k_Alias, k_Dep] : k_Pkg.m_Requirements)
            {
                (void)k_Alias;
                if (k_Dep.m_Git.empty() || !k_Dep.m_IsGitSource)
                {
                    continue;
                }
                const auto k_Raw = k_RawKeyOf(k_SpecOfDep(k_Dep));
                const auto k_Key = k_CanonicalKey(k_Raw.first, k_Raw.second);
                const auto k_Actual = std::pair{k_Dep.m_Git, k_Dep.m_Subdir};
                const auto k_It = nonNestedByActual.find(k_Actual);
                if (k_It == nonNestedByActual.end())
                {
                    nonNestedByActual.emplace(k_Actual, NonNestedRef{k_Key, k_Dep.m_Rev, k_Dep.m_ResolvedTag});
                    continue;
                }
                const auto k_TargetKey = k_CanonicalKey(k_It->second.m_Key.first, k_It->second.m_Key.second);
                if (k_TargetKey == k_Key)
                {
                    continue;
                }
                auto& dst = groups[k_TargetKey];
                const auto& src = groups[k_Key];
                for (const auto& c : src.m_Constraints)
                {
                    if (std::find(dst.m_Constraints.begin(), dst.m_Constraints.end(), c) == dst.m_Constraints.end())
                    {
                        dst.m_Constraints.push_back(c);
                    }
                }
                unifiedKeys[k_Key] = k_TargetKey;
                groups.erase(k_Key);
                const std::string k_PrevDstTag = dst.m_ChosenTag;
                if (!k_TryKeptPin(dst))
                {
                    if (auto ok = k_ResolveGroup(k_Dep.m_Git, dst); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                }
                if (dst.m_ChosenRev != k_It->second.m_Rev || dst.m_ChosenRev != k_Dep.m_Rev ||
                    dst.m_ChosenTag != k_PrevDstTag ||
                    (!k_It->second.m_ResolvedTag.empty() && dst.m_ChosenTag != k_It->second.m_ResolvedTag) ||
                    (!k_Dep.m_Version.empty() && k_Dep.m_ResolvedTag != dst.m_ChosenTag))
                {
                    needRestart = true;
                }
            }
        }
        if (!needRestart)
        {
            for (const auto& [k_PkgId, k_Pkg] : graph.m_Packages)
            {
                (void)k_PkgId;
                for (const auto& [k_Alias, k_Dep] : k_Pkg.m_Requirements)
                {
                    (void)k_Alias;
                    if (k_Dep.m_IsRegistrySource)
                    {
                        const auto k_RegIt = regGroups.find({k_Dep.m_Registry, k_Dep.m_RegistryPackage});
                        if (k_RegIt == regGroups.end() ||
                            k_Dep.m_ArchiveSha256 != k_RegIt->second.m_ChosenArchiveSha256)
                        {
                            needRestart = true;
                            break;
                        }
                        continue;
                    }
                    if (k_Dep.m_Git.empty() || !k_Dep.m_IsGitSource)
                    {
                        continue;
                    }
                    const auto k_Raw = k_RawKeyOf(k_SpecOfDep(k_Dep));
                    const auto k_Key = k_CanonicalKey(k_Raw.first, k_Raw.second);
                    const auto k_GroupIt = groups.find(k_Key);
                    if (k_GroupIt == groups.end() || k_Dep.m_Rev != k_GroupIt->second.m_ChosenRev ||
                        (!k_Dep.m_Version.empty() && k_Dep.m_ResolvedTag != k_GroupIt->second.m_ChosenTag))
                    {
                        needRestart = true;
                        break;
                    }
                }
                if (needRestart)
                {
                    break;
                }
            }
        }
        if (needRestart)
        {
            if (auto ok = k_PruneInactiveConstraints(graph, {}, nullptr, {}); !ok)
            {
                return std::unexpected(ok.error());
            }
            continue;
        }
        // Phase 2: all non-nested edges sharing `(git, actual_subdir)` have
        // converged; reject any conflicting commits across all git edges (including
        // nested checkout path dependencies).
        struct EdgeRef
        {
            std::string m_Rev;
            std::string m_Requirer;
            std::string m_Desc;
            bool m_IsNestedPath = false;
            std::string m_NestedRequirer;
            std::string m_NestedDesc;
        };
        std::map<std::pair<std::string, std::string>, EdgeRef> byActual;
        for (const auto& [k_PkgId, k_Pkg] : graph.m_Packages)
        {
            (void)k_PkgId;
            for (const auto& [k_Alias, k_Dep] : k_Pkg.m_Requirements)
            {
                (void)k_Alias;
                if (k_Dep.m_Git.empty())
                {
                    continue;
                }
                const bool k_IsNestedPath = !k_Dep.m_IsGitSource;
                const std::string k_Desc = k_IsNestedPath
                                               ? ("path dependency inside git checkout at rev '" + k_Dep.m_Rev + "'")
                                               : DescribeGitConstraint(k_SpecOfDep(k_Dep));
                const auto k_Actual = std::pair{k_Dep.m_Git, k_Dep.m_Subdir};
                const auto k_It = byActual.find(k_Actual);
                if (k_It == byActual.end())
                {
                    byActual.emplace(k_Actual, EdgeRef{k_Dep.m_Rev, k_Pkg.m_Name, k_Desc, k_IsNestedPath,
                                                       k_IsNestedPath ? k_Pkg.m_Name : std::string{},
                                                       k_IsNestedPath ? k_Desc : std::string{}});
                    continue;
                }
                if (k_Dep.m_Rev != k_It->second.m_Rev)
                {
                    const std::string& otherReq = !k_It->second.m_NestedRequirer.empty() ? k_It->second.m_NestedRequirer
                                                                                         : k_It->second.m_Requirer;
                    const std::string& otherDesc =
                        !k_It->second.m_NestedDesc.empty() ? k_It->second.m_NestedDesc : k_It->second.m_Desc;
                    std::string msg = "conflicting git dependency for ";
                    msg += k_Dep.m_Git;
                    msg += ": package '";
                    msg += otherReq;
                    msg += "' (requires ";
                    msg += otherDesc;
                    msg += ") and package '";
                    msg += k_Pkg.m_Name;
                    msg += "' (requires ";
                    msg += k_Desc;
                    msg += ") resolve to different commits (";
                    msg += k_It->second.m_Rev;
                    msg += " vs ";
                    msg += k_Dep.m_Rev;
                    msg += ')';
                    return PackageError("PKG0001", msg);
                }
                if (k_IsNestedPath)
                {
                    if (k_It->second.m_NestedRequirer.empty())
                    {
                        k_It->second.m_NestedRequirer = k_Pkg.m_Name;
                        k_It->second.m_NestedDesc = k_Desc;
                    }
                }
                else if (k_It->second.m_IsNestedPath)
                {
                    k_It->second.m_Requirer = k_Pkg.m_Name;
                    k_It->second.m_Desc = k_Desc;
                    k_It->second.m_IsNestedPath = false;
                }
            }
        }
        PopulateGitPackageSelectors(graph);
        if (auto ok = ValidateCycle(graph); !ok)
        {
            return std::unexpected(ok.error());
        }
        return graph;
    }
    return PackageError("PKG0001", "git dependency constraint resolution did not converge");
}

} // namespace Agni::Project::Internal
