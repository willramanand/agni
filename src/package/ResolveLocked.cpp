#include "package/ResolveLocked.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "GitSource.hpp"
#include "package/DependencyChoice.hpp"
#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/Error.hpp"
#include "package/GraphChecks.hpp"
#include "package/LockFormat.hpp"
#include "package/LockWriter.hpp"
#include "package/Manifest.hpp"
#include "package/ManifestSection.hpp"
#include "package/PackageGraph.hpp"
#include "package/Paths.hpp"
#include "RegistrySource.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project::Internal
{
namespace Fs = std::filesystem;
namespace
{

// One `[[packages]]` row of agni.lock, checked without touching the package it
// names.
struct LockedEntry
{
    std::string m_Id, m_Name, m_Version, m_Declaration, m_Path;
    std::string m_Git, m_Rev, m_Checksum, m_Subdir; // RF2.c PK.1 & G0.1
    std::vector<std::string> m_GitTags, m_GitBranches;
    std::string m_Registry, m_ArchiveSha256; // G0.2
    Fs::path m_Selected;                     // weakly canonical root / path (git/registry: empty until
                                             // loaded)
    Fs::path m_LogicalSelected;              // un-dereferenced logical path for non-git path rows
    std::map<std::string, std::string> m_Edges;
};

// `lock_fingerprint` spelling: two unpadded lowercase hex FNV-64 values (2..32
// digits).
auto LockDigest(std::string_view value) -> bool
{
    return value.size() >= 2 && value.size() <= 32 &&
           std::all_of(value.begin(), value.end(),
                       [](char c)
                       {
                           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                       });
}

auto SameRootName(const Fs::path& left, const Fs::path& right) -> bool
{
#ifdef _WIN32
    // Drive letters and UNC server names are case-insensitive (`c:` is the
    // project's `C:`), and
    // `//server` is the same root as `\\server`: fold case and separators before
    // comparing.
    const auto& a = left.native();
    const auto& b = right.native();
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(),
                      [](auto x, auto y)
                      {
                          const auto k_Fold = [](auto c)
                          {
                              if (c == '/')
                              {
                                  return static_cast<decltype(c)>('\\');
                              }
                              return c >= 'A' && c <= 'Z' ? static_cast<decltype(c)>(c - 'A' + 'a') : c;
                          };
                          return k_Fold(x) == k_Fold(y);
                      });
#else
    return left == right;
#endif
}

// Audit #13 (D-C1): a recorded path is relative to the project (`..` allowed:
// sibling path dependencies are legal), or absolute only on another root name
// (lexically_relative has no spelling for it, so `portable` writes it
// absolute). No NUL bytes, never empty. Returns the selected directory; a path
// the OS cannot represent or resolve is PKG0007, never a throw.
auto LockedPath(const Fs::path& root, const std::string& path) -> std::expected<Fs::path, Error>
{
    if (path.empty() || path.find('\0') != std::string::npos)
    {
        return PackageError("PKG0007", "invalid locked package path");
    }
    const Fs::path k_Recorded(path);
    const bool k_Allowed = !k_Recorded.has_root_path() ||
                           (k_Recorded.is_absolute() && !SameRootName(k_Recorded.root_name(), root.root_name()));
    if (!k_Allowed)
    {
        return PackageError("PKG0007", "locked package paths must be relative to the project: " + path);
    }
    const Fs::path k_Target = k_Recorded.has_root_path() ? k_Recorded : NormalizeLogical(root / k_Recorded);
    std::error_code ec;
    auto selected = Fs::weakly_canonical(k_Target, ec);
    if (ec)
    {
        return PackageError("PKG0007", "invalid locked package path");
    }
    return selected;
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

// Audit #13: every lock entry is validated (fields, digests, paths) and reached
// from the root over the lock's own edges before any package is loaded. Loading
// then walks from the root and opens a package only when a loaded manifest
// declares its path, so a lock can never make the tool read a directory the
// manifests do not name; any mismatch is a stale lock. `members` (D-B20): the
// canonical member roots of the workspace at `root`, in manifest order (empty:
// a single package at `root`). A lock of the other shape, or naming other
// members, is stale.
auto ReadLockedGraph(GitFetch gitFetch, const Fs::path& root, const toml::table& data,
                     const std::vector<Fs::path>& members, const Fs::path& logicalRoot, bool locked, bool offline)
    -> std::expected<std::optional<Graph>, Error>
{
    const Fs::path k_EffLogicalRoot = logicalRoot.empty() ? NormalizeLogical(root) : NormalizeLogical(logicalRoot);
    const auto* nodes = data["packages"].as_array();
    // No count cap for current locks: the lock is bounded by MetadataSizeLimit()
    // bytes (on read and write), and the package graph it records has no size
    // limit.
    if (!nodes || nodes->empty())
    {
        return PackageError("PKG0007", "lock requires at least one package selection");
    }
    for (const auto& [key, unused] : data)
    {
        (void)unused;
        if (key.str() != "format_version" && key.str() != "root" && key.str() != "members" && key.str() != "packages" &&
            key.str() != "c_import" && key.str() != "c_source" && key.str() != "link_library")
        {
            return PackageError("PKG0007", "unsupported lock metadata: " + ShownKey(key.str()));
        }
    }
    std::vector<std::string> roots;
    if (members.empty())
    {
        if (data.contains("members"))
        {
            return std::optional<Graph>{};
        }
        auto rootId = RequireString(data, "root");
        if (!rootId)
        {
            return std::unexpected(rootId.error());
        }
        roots.push_back(std::move(*rootId));
    }
    else
    {
        if (data.contains("root"))
        {
            return std::optional<Graph>{};
        }
        const auto* listed = data["members"].as_array();
        if (!listed)
        {
            return PackageError("PKG0007", "lock members must be an array of package identities");
        }
        for (const auto& node : *listed)
        {
            const auto k_Id = node.value<std::string>();
            if (!k_Id)
            {
                return PackageError("PKG0007", "lock members must be an array of package identities");
            }
            roots.push_back(*k_Id);
        }
        if (roots.size() != members.size())
        {
            return std::optional<Graph>{};
        }
    }
    const int64_t k_FmtVer = data["format_version"].value_or(int64_t{0});
    const auto& entry = roots.front();
    std::map<std::string, LockedEntry> entries;
    std::set<Fs::path> paths;
    std::set<std::tuple<std::string, std::string, std::string>> gitSources;
    std::set<std::pair<std::string, std::string>> regSources;
    for (const auto& node : *nodes)
    {
        const auto* selection = node.as_table();
        const auto k_Source = selection ? (*selection)["source"].value_or(std::string{}) : std::string{};
        if (k_Source != "path" && k_Source != "git" && k_Source != "registry")
        {
            return PackageError("PKG0901", "only locked path, git, and registry sources are implemented");
        }
        const bool k_FromGit = k_Source == "git";
        const bool k_FromRegistry = k_Source == "registry";
        if (k_FromRegistry && k_FmtVer != k_LockRegistryFormatVersion)
        {
            return PackageError("PKG0007", "locked registry dependencies require format_version = 4");
        }
        static const std::set<std::string_view> k_PathFields = {"id",   "name",        "version",      "source",
                                                                "path", "declaration", "dependencies", "features"};
        static const std::set<std::string_view> k_GitFields = {
            "id",           "name",     "version", "source", "git",  "rev",    "checksum", "declaration",
            "dependencies", "features", "subdir",  "tag",    "tags", "branch", "branches"};
        static const std::set<std::string_view> k_RegFields = {
            "id",       "name",        "version",      "source",  "registry", "archive_sha256",
            "checksum", "declaration", "dependencies", "features"};
        const auto& allowedFields = k_FromRegistry ? k_RegFields : k_FromGit ? k_GitFields : k_PathFields;
        for (const auto& [key, unused] : *selection)
        {
            (void)unused;
            if (!allowedFields.contains(key.str()))
            {
                return PackageError("PKG0007", "unsupported locked package metadata");
            }
        }
        // H5.3a slice 2 trust boundary (a checked-in lock may be hostile):
        // `features` is a bounded array of feature-name spellings; the value is
        // never echoed. Whether it matches the manifests' resolution is the
        // locked_graph comparison below.
        if (selection->contains("features"))
        {
            const auto* names = (*selection)["features"].as_array();
            if (!names || names->size() > Agni::k_MaxBuildFeatures ||
                !std::all_of(names->begin(), names->end(),
                             [](const toml::node& name)
                             {
                                 const auto* text = name.as_string();
                                 return text && Agni::ValidBuildName(text->get());
                             }))
            {
                return PackageError("PKG0007", "locked package features must be an array of at "
                                               "most " +
                                                   std::to_string(Agni::k_MaxBuildFeatures) + " feature names");
            }
        }
        // Filled in place: a moved LockedEntry would instantiate its implicit move
        // constructor, which can throw under MSVC (std::map's move constructor
        // allocates a head node).
        const auto k_Id = RequireString(*selection, "id");
        if (!k_Id)
        {
            return std::unexpected(k_Id.error());
        }
        const auto [k_Slot, k_Inserted] = entries.try_emplace(*k_Id);
        if (!k_Inserted)
        {
            return PackageError("PKG0007", "duplicate locked package identity");
        }
        auto& row = k_Slot->second;
        row.m_Id = *k_Id;
        auto fName = RequireString(*selection, "name");
        if (!fName)
        {
            return std::unexpected(fName.error());
        }
        auto fVersion = RequireString(*selection, "version");
        if (!fVersion)
        {
            return std::unexpected(fVersion.error());
        }
        auto fDecl = RequireString(*selection, "declaration");
        if (!fDecl)
        {
            return std::unexpected(fDecl.error());
        }
        row.m_Name = std::move(*fName);
        row.m_Version = std::move(*fVersion);
        row.m_Declaration = std::move(*fDecl);
        if (k_FromGit)
        {
            // RF2.c PK.1 trust boundary: a checked-in lock may be hostile. The URL /
            // rev pass the manifest's checks and the checksum is a BLAKE3 hex digest;
            // nothing is fetched until a loaded manifest declares this (url, rev)
            // (the load walk below).
            auto fGit = RequireString(*selection, "git");
            if (!fGit)
            {
                return std::unexpected(fGit.error());
            }
            auto fRev = RequireString(*selection, "rev");
            if (!fRev)
            {
                return std::unexpected(fRev.error());
            }
            auto fSum = RequireString(*selection, "checksum");
            if (!fSum)
            {
                return std::unexpected(fSum.error());
            }
            row.m_Git = std::move(*fGit);
            row.m_Rev = std::move(*fRev);
            row.m_Checksum = std::move(*fSum);
            if (!ValidGitUrl(row.m_Git) || !ValidGitRev(row.m_Rev) || !ValidLockChecksum(row.m_Checksum))
            {
                return PackageError("PKG0007", "invalid locked git source: " + ShownKey(row.m_Id));
            }
            // `subdir`: a package nested in a multi-package repository (absent at its
            // root).
            if (selection->contains("subdir"))
            {
                auto fSub = RequireString(*selection, "subdir");
                if (!fSub)
                {
                    return std::unexpected(fSub.error());
                }
                row.m_Subdir = std::move(*fSub);
                if (!LockedSubdir(row.m_Subdir))
                {
                    return PackageError("PKG0007", "invalid locked git subdirectory: " + ShownKey(row.m_Id));
                }
            }
            const std::string k_TagErr = "invalid locked git tag: " + ShownKey(row.m_Id);
            auto tags = ReadLockGitRefs(*selection, "tag", "tags", k_TagErr.c_str());
            if (!tags)
            {
                return std::unexpected(tags.error());
            }
            row.m_GitTags = std::move(*tags);
            const std::string k_BranchErr = "invalid locked git branch: " + ShownKey(row.m_Id);
            auto branches = ReadLockGitRefs(*selection, "branch", "branches", k_BranchErr.c_str());
            if (!branches)
            {
                return std::unexpected(branches.error());
            }
            row.m_GitBranches = std::move(*branches);
            if (!gitSources.insert({row.m_Git, row.m_Rev, row.m_Subdir}).second)
            {
                return PackageError("PKG0007", "the lock duplicates one git package source");
            }
        }
        else if (k_FromRegistry)
        {
            auto fReg = RequireString(*selection, "registry");
            if (!fReg)
            {
                return std::unexpected(fReg.error());
            }
            auto fSha = RequireString(*selection, "archive_sha256");
            if (!fSha)
            {
                return std::unexpected(fSha.error());
            }
            auto fSum = RequireString(*selection, "checksum");
            if (!fSum)
            {
                return std::unexpected(fSum.error());
            }
            row.m_Registry = std::move(*fReg);
            row.m_ArchiveSha256 = std::move(*fSha);
            row.m_Checksum = std::move(*fSum);
            if (!ValidRegistryUrl(row.m_Registry) || !ValidLockChecksum(row.m_ArchiveSha256) ||
                !ValidLockChecksum(row.m_Checksum) || !ParseSemver(row.m_Version))
            {
                return PackageError("PKG0007", "invalid locked registry source: " + ShownKey(row.m_Id));
            }
            if (!regSources.insert({row.m_Registry, row.m_Name}).second)
            {
                return PackageError("PKG0007", "the lock duplicates one registry package source");
            }
        }
        else
        {
            auto fPath = RequireString(*selection, "path");
            if (!fPath)
            {
                return std::unexpected(fPath.error());
            }
            row.m_Path = std::move(*fPath);
        }
        if (!row.m_Id.starts_with("p_") || !LockDigest(std::string_view(row.m_Id).substr(2)))
        {
            return PackageError("PKG0007", "invalid locked package identity: " + ShownKey(row.m_Id));
        }
        if (!LockDigest(row.m_Declaration))
        {
            return PackageError("PKG0007", "invalid locked declaration digest: " + ShownKey(row.m_Id));
        }
        if (!k_FromGit && !k_FromRegistry)
        {
            auto selected = LockedPath(k_EffLogicalRoot, row.m_Path);
            if (!selected)
            {
                return std::unexpected(selected.error());
            }
            row.m_Selected = std::move(*selected);
            if (!paths.insert(row.m_Selected).second)
            {
                return PackageError("PKG0007", "the lock duplicates one local package source");
            }
            const Fs::path k_Recorded(row.m_Path);
            if (k_Recorded.has_root_path())
            {
                row.m_LogicalSelected = row.m_Selected;
            }
            else
            {
                row.m_LogicalSelected = NormalizeLogical(k_EffLogicalRoot / k_Recorded);
                if (row.m_LogicalSelected.lexically_relative(k_EffLogicalRoot).empty())
                {
                    row.m_LogicalSelected = row.m_Selected;
                }
            }
        }
        const auto* dependencies = (*selection)["dependencies"].as_table();
        if (!dependencies)
        {
            return PackageError("PKG0007", "locked dependency edges must be a table");
        }
        for (const auto& [alias, target] : *dependencies)
        {
            auto selected = target.value<std::string>();
            if (!ValidAlias(std::string(alias.str())) || !selected)
            {
                return PackageError("PKG0007", "invalid locked dependency edge");
            }
            row.m_Edges.emplace(alias.str(), *selected);
        }
    }
    for (size_t k = 0; k < roots.size(); ++k)
    {
        const auto& selects = members.empty() ? root : members[k];
        if (!entries.contains(roots[k]) || !entries.at(roots[k]).m_Git.empty() ||
            !entries.at(roots[k]).m_Registry.empty() || entries.at(roots[k]).m_Selected != selects)
        {
            if (!members.empty())
            {
                return std::optional<Graph>{}; // the workspace's member list changed
                                               // since the lock was written
            }
            return PackageError("PKG0007", "lock root does not select the current project");
        }
    }
    // Reachability over the lock alone (no package loaded yet).
    std::set<std::string> reached(roots.begin(), roots.end());
    for (std::vector<std::string> work = roots; !work.empty();)
    {
        const auto k_Id = work.back();
        work.pop_back();
        for (const auto& [k_Alias, k_Target] : entries.at(k_Id).m_Edges)
        {
            (void)k_Alias;
            if (!entries.contains(k_Target))
            {
                return PackageError("PKG0007", "lock refers to an unavailable package identity: " + k_Target);
            }
            if (reached.insert(k_Target).second)
            {
                work.push_back(k_Target);
            }
        }
    }
    if (reached.size() != entries.size())
    {
        for (const auto& [k_Id, k_Unused] : entries)
        {
            (void)k_Unused;
            if (!reached.contains(k_Id))
            {
                return PackageError("PKG0007", "lock contains a package unreachable from its root: " + k_Id);
            }
        }
    }
    Graph graph;
    graph.m_Root = root;
    graph.m_LogicalRoot = k_EffLogicalRoot;
    graph.m_Entry = entry;
    if (!members.empty())
    {
        graph.m_Members = roots;
    }
    // Deduplicate verified checkouts (and BLAKE3 tree hashes) across ReadLockedGraph and ReadPackage,
    // and resolve registry configs lazily without network (TryRegistryCheckout hydrates on cache miss).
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
    std::set<std::string> queued(roots.begin(), roots.end());
    for (std::vector<std::string> work = roots; !work.empty();)
    {
        const auto k_Id = work.back();
        work.pop_back();
        auto& row = entries.at(k_Id);
        if (!row.m_Git.empty())
        {
            // RF2.c PK.1: the checkout's content must be what the lock pins, checked
            // before any file of it (its manifest included) is read.
            const auto k_Checkout = TryGitCheckout(row.m_Git, row.m_Rev, gitFetch);
            if (!k_Checkout)
            {
                return std::unexpected(k_Checkout.error());
            }
            if (GitOrigin(*k_Checkout)->m_Checksum != row.m_Checksum)
            {
                return PackageError("PKG0007", "git dependency content does not match its lockfile checksum: " +
                                                   row.m_Git + " " + row.m_Rev);
            }
            if (row.m_Subdir.empty())
            {
                row.m_Selected = *k_Checkout;
            }
            else
            {
                auto contained = ContainedPath(*k_Checkout, row.m_Subdir);
                if (!contained)
                {
                    return std::unexpected(contained.error());
                }
                row.m_Selected = std::move(*contained);
            }
            row.m_LogicalSelected = row.m_Selected;
            std::error_code missing;
            if (!Fs::is_directory(row.m_Selected, missing))
            {
                return PackageError("PKG0007", "locked git subdirectory is not in the checkout: " + ShownKey(row.m_Id));
            }
        }
        else if (!row.m_Registry.empty())
        {
            const auto k_Cfg = k_ResolveRegCfg(row.m_Registry);
            if (!k_Cfg)
            {
                return std::unexpected(k_Cfg.error());
            }
            const auto k_Checkout =
                TryRegistryCheckout(**k_Cfg, row.m_Name, row.m_Version, row.m_ArchiveSha256, row.m_Checksum, gitFetch);
            if (!k_Checkout)
            {
                return std::unexpected(k_Checkout.error());
            }
            if (FindRegistryOrigin(*k_Checkout)->m_Checksum != row.m_Checksum)
            {
                return PackageError("PKG0007", "registry dependency content does not match its lockfile "
                                               "checksum: " +
                                                   row.m_Name + " " + row.m_Version);
            }
            row.m_Selected = *k_Checkout;
            row.m_LogicalSelected = *k_Checkout;
            const auto k_CachedIdx = TryReadCachedSparseIndex(**k_Cfg, row.m_Name);
            if (!k_CachedIdx)
            {
                return std::unexpected(k_CachedIdx.error());
            }
            for (const auto& iv : *k_CachedIdx)
            {
                if (iv.m_Vers == row.m_Version && iv.m_Yanked)
                {
                    graph.m_Warnings.push_back("locked registry package '" + row.m_Name + "' " + row.m_Version +
                                               " is yanked");
                    break;
                }
            }
        }
        bool stale = false;
        const GitResolverFn k_Resolver =
            [&](const std::string&, const std::string& alias,
                const GitDepSpec& spec) -> std::expected<std::optional<GitResolvedChoice>, Error>
        {
            const auto k_Edge = row.m_Edges.find(alias);
            if (k_Edge == row.m_Edges.end())
            {
                stale = true;
                return std::optional<GitResolvedChoice>{std::nullopt};
            }
            const auto& target = entries.at(k_Edge->second);
            const auto k_HasTag = [&](const std::string& t)
            {
                return std::find(target.m_GitTags.begin(), target.m_GitTags.end(), t) != target.m_GitTags.end();
            };
            const auto k_HasBranch = [&](const std::string& b)
            {
                return std::find(target.m_GitBranches.begin(), target.m_GitBranches.end(), b) !=
                       target.m_GitBranches.end();
            };
            std::string matchedVersionTag;
            if (!spec.m_Version.empty())
            {
                const std::string& pkgHint = spec.m_Package.empty() ? target.m_Name : spec.m_Package;
                const bool k_PkgOnly = HasPackageSemverTags(target.m_GitTags, pkgHint);
                if (!spec.m_Package.empty())
                {
                    for (const auto& t : target.m_GitTags)
                    {
                        if (TagMatchesSemverReqs(t, {spec.m_Version}, pkgHint, k_PkgOnly))
                        {
                            matchedVersionTag = t;
                            break;
                        }
                    }
                }
                else
                {
                    const auto k_SubBase = GitSubdirBasename(spec.m_Subdir);
                    if (!k_SubBase.empty())
                    {
                        for (const auto& t : target.m_GitTags)
                        {
                            if (TagMatchesSemverReqs(t, {spec.m_Version}, k_SubBase, true))
                            {
                                matchedVersionTag = t;
                                break;
                            }
                        }
                    }
                    if (matchedVersionTag.empty())
                    {
                        for (const auto& t : target.m_GitTags)
                        {
                            if (TagMatchesSemverReqs(t, {spec.m_Version}, "", false))
                            {
                                matchedVersionTag = t;
                                break;
                            }
                        }
                    }
                    if (matchedVersionTag.empty())
                    {
                        for (const auto& t : target.m_GitTags)
                        {
                            if (TagMatchesSemverReqs(t, {spec.m_Version}, pkgHint, k_PkgOnly))
                            {
                                matchedVersionTag = t;
                                break;
                            }
                        }
                    }
                }
            }
            if (target.m_Git != spec.m_Url || (spec.m_Package.empty() && target.m_Subdir != spec.m_Subdir) ||
                (!spec.m_Rev.empty() && !target.m_Rev.starts_with(spec.m_Rev)) ||
                (!spec.m_Tag.empty() && !k_HasTag(spec.m_Tag)) ||
                (!spec.m_Branch.empty() && !k_HasBranch(spec.m_Branch)) ||
                (!spec.m_Version.empty() && matchedVersionTag.empty()) ||
                (!spec.m_Package.empty() && target.m_Name != spec.m_Package))
            {
                stale = true;
                return std::optional<GitResolvedChoice>{std::nullopt};
            }
            return std::optional<GitResolvedChoice>{
                GitResolvedChoice{target.m_Rev, target.m_Subdir, true, matchedVersionTag}};
        };
        const RegistryResolverFn k_RegResolver =
            [&](const std::string&, const std::string& alias,
                const RegistryDepSpec& spec) -> std::expected<std::optional<RegistryResolvedChoice>, Error>
        {
            const auto k_Edge = row.m_Edges.find(alias);
            if (k_Edge == row.m_Edges.end())
            {
                stale = true;
                return std::optional<RegistryResolvedChoice>{std::nullopt};
            }
            const auto& target = entries.at(k_Edge->second);
            const auto k_Sv = ParseSemver(target.m_Version);
            if (target.m_Registry.empty() || target.m_Registry != spec.m_Registry || target.m_Name != spec.m_Package ||
                !k_Sv || !SemverReqMatches(*k_Sv, spec.m_Version))
            {
                stale = true;
                return std::optional<RegistryResolvedChoice>{std::nullopt};
            }
            const auto k_Cfg = k_ResolveRegCfg(target.m_Registry);
            if (!k_Cfg)
            {
                return std::unexpected(k_Cfg.error());
            }
            return std::optional<RegistryResolvedChoice>{
                RegistryResolvedChoice{target.m_Version, target.m_ArchiveSha256, target.m_Checksum, **k_Cfg}};
        };
        std::shared_ptr<const ProjectInputs> extension;
        auto packageRes = ReadPackage(gitFetch, row.m_Selected, root, row.m_LogicalSelected, k_EffLogicalRoot, nullptr,
                                      &k_Resolver, true, &k_RegResolver, &extension);
        if (!packageRes)
        {
            return std::unexpected(packageRes.error());
        }
        auto& package = *packageRes;
        if (!row.m_Registry.empty() && !stale && (package.m_Name != row.m_Name || package.m_Version != row.m_Version))
        {
            return PackageError("PKG0007", "locked registry archive manifest identity mismatch: expected " +
                                               row.m_Name + " " + row.m_Version + ", found " + package.m_Name + " " +
                                               package.m_Version);
        }
        if (stale || package.m_Id != k_Id || package.m_Name != row.m_Name || package.m_Version != row.m_Version ||
            package.m_Declaration != row.m_Declaration || package.m_Requirements.size() != row.m_Edges.size())
        {
            return std::optional<Graph>{};
        }
        for (const auto& [k_Alias, k_Requirement] : package.m_Requirements)
        {
            const auto k_Edge = row.m_Edges.find(k_Alias);
            if (k_Edge == row.m_Edges.end())
            {
                return std::optional<Graph>{};
            }
            const auto& target = entries.at(k_Edge->second);
            // Checked before the target loads: only declared paths are ever opened.
            const bool k_SameSource =
                k_Requirement.m_IsRegistrySource ? (target.m_Registry == k_Requirement.m_Registry &&
                                                    target.m_Name == k_Requirement.m_RegistryPackage &&
                                                    target.m_ArchiveSha256 == k_Requirement.m_ArchiveSha256)
                : k_Requirement.m_Git.empty()
                    ? (target.m_Git.empty() && target.m_Registry.empty() && target.m_Selected == k_Requirement.m_Path)
                    : (target.m_Git == k_Requirement.m_Git && target.m_Rev == k_Requirement.m_Rev &&
                       target.m_Subdir == k_Requirement.m_Subdir);
            if (!k_SameSource || (k_Requirement.m_Git.empty() && !k_Requirement.m_IsRegistrySource &&
                                  !k_Requirement.m_Version.empty() && target.m_Version != k_Requirement.m_Version))
            {
                return std::optional<Graph>{};
            }
            if (queued.insert(k_Edge->second).second)
            {
                work.push_back(k_Edge->second);
            }
        }
        package.m_Dependencies = row.m_Edges;
        graph.m_Packages.emplace(k_Id, std::move(package));
        if (extension)
        {
            graph.m_ProjectInputs.emplace(k_Id, std::move(extension));
        }
    }
    std::set<std::string> hasPackageSelector;
    for (const auto& [k_PkgId, k_Pkg] : graph.m_Packages)
    {
        (void)k_PkgId;
        for (const auto& [k_Alias, k_Dep] : k_Pkg.m_Requirements)
        {
            if (!k_Dep.m_Git.empty() && !k_Dep.m_GitPackage.empty())
            {
                hasPackageSelector.insert(k_Pkg.m_Dependencies.at(k_Alias));
            }
        }
    }
    for (auto& [k_PkgId, pkg] : graph.m_Packages)
    {
        (void)k_PkgId;
        for (auto& [k_Alias, dep] : pkg.m_Requirements)
        {
            if (!dep.m_IsGitSource || dep.m_Version.empty() || !dep.m_GitPackage.empty())
            {
                continue;
            }
            const auto& targetId = pkg.m_Dependencies.at(k_Alias);
            const auto& targetEntry = entries.at(targetId);
            const bool k_UsePkg = hasPackageSelector.contains(targetId);
            if (k_UsePkg && !HasPackageSemverTags(targetEntry.m_GitTags, targetEntry.m_Name))
            {
                continue;
            }
            const std::string_view k_PkgHint = k_UsePkg ? std::string_view(targetEntry.m_Name) : std::string_view{};
            if (TagMatchesSemverReqs(dep.m_ResolvedTag, {dep.m_Version}, k_PkgHint, k_UsePkg))
            {
                continue;
            }
            const auto k_SubBase = GitSubdirBasename(dep.m_Subdir);
            if (!k_UsePkg && !k_SubBase.empty() &&
                TagMatchesSemverReqs(dep.m_ResolvedTag, {dep.m_Version}, k_SubBase, true))
            {
                continue;
            }
            std::string matchedTag;
            if (!k_UsePkg && !k_SubBase.empty())
            {
                for (const auto& t : targetEntry.m_GitTags)
                {
                    if (TagMatchesSemverReqs(t, {dep.m_Version}, k_SubBase, true))
                    {
                        matchedTag = t;
                        break;
                    }
                }
            }
            if (matchedTag.empty())
            {
                for (const auto& t : targetEntry.m_GitTags)
                {
                    if (TagMatchesSemverReqs(t, {dep.m_Version}, k_PkgHint, k_UsePkg))
                    {
                        matchedTag = t;
                        break;
                    }
                }
            }
            if (matchedTag.empty())
            {
                return std::optional<Graph>{};
            }
            dep.m_ResolvedTag = std::move(matchedTag);
        }
    }
    PopulateGitPackageSelectors(graph);
    if (auto ok = ValidateCycle(graph); !ok)
    {
        return std::unexpected(ok.error());
    }
    // D791 / VG G3a: `[[c_import]]` and `[[c_source]]` rows are build outputs,
    // not selections.
    auto selections = data;
    selections.erase("c_import");
    selections.erase("c_source");
    selections.erase("link_library"); // CI.2
    auto encoded = EncodeLock(graph);
    if (!encoded)
    {
        return std::unexpected(encoded.error());
    }
    if (selections != *encoded)
    {
        return PackageError("PKG0007", "locked metadata is inconsistent with its declared selections");
    }
    if (locked && !offline)
    {
        std::map<std::pair<std::string, std::string>, std::string> checkedTags;
        for (const auto& [k_PkgId, k_Pkg] : graph.m_Packages)
        {
            (void)k_PkgId;
            for (const auto& [k_Alias, k_Req] : k_Pkg.m_Requirements)
            {
                if (k_Req.m_Git.empty())
                {
                    continue;
                }
                const auto& target = graph.m_Packages.at(k_Pkg.m_Dependencies.at(k_Alias));
                const std::string k_TagName = !k_Req.m_GitTag.empty()    ? k_Req.m_GitTag
                                              : !k_Req.m_Version.empty() ? k_Req.m_ResolvedTag
                                                                         : std::string{};
                if (k_TagName.empty())
                {
                    continue;
                }
                const auto k_Key = std::pair{k_Req.m_Git, k_TagName};
                auto it = checkedTags.find(k_Key);
                if (it == checkedTags.end())
                {
                    auto remoteRev = TryGitResolveTag(k_Req.m_Git, k_TagName, GitFetch::Allowed);
                    if (!remoteRev)
                    {
                        if (remoteRev.error().m_Code == "PKG0002")
                        {
                            return PackageError("PKG0007", "git tag '" + k_TagName + "' for " + k_Req.m_Git +
                                                               " no longer resolves to locked rev " + target.m_Rev +
                                                               "; run " + std::string(k_ToolName) + " update");
                        }
                        return std::unexpected(remoteRev.error());
                    }
                    it = checkedTags.emplace(k_Key, std::move(*remoteRev)).first;
                }
                if (it->second != target.m_Rev)
                {
                    return PackageError("PKG0007", "git tag '" + k_TagName + "' for " + k_Req.m_Git + " moved from " +
                                                       target.m_Rev + " to " + it->second + "; run " +
                                                       std::string(k_ToolName) + " update to refresh " +
                                                       LockPath(graph.m_Root).filename().string());
                }
            }
        }
    }
    graph.m_ReusedLock = true;
    return std::optional<Graph>{std::move(graph)};
}

} // namespace Agni::Project::Internal
