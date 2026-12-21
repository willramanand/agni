#include "package/Workspace.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "package/Paths.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "toml_include.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
} // namespace Agni::Project

namespace Agni::Project::Internal
{
namespace
{

// The `[workspace]` of the manifest in `directory`, checked: only `members`,
// each a relative directory inside the root (`contained`: no absolute path, no
// escape through `..` or links) holding a agni.toml without its own
// `[workspace]`, no repeats. Values are never echoed.
auto WorkspaceAt(const Fs::path& directory) -> std::expected<std::optional<Workspace>, Error>
{
    const auto k_Manifest = ManifestIn(directory);
    if (!k_Manifest)
    {
        return std::optional<Workspace>{std::nullopt};
    }
    const auto k_Data = ReadDocument(*k_Manifest);
    if (!k_Data)
    {
        return std::unexpected(k_Data.error());
    }
    if (!k_Data->contains("workspace"))
    {
        return std::optional<Workspace>{std::nullopt};
    }
    const auto* table = (*k_Data)["workspace"].as_table();
    if (!table)
    {
        return PackageError("PKG0001", "[workspace] must be a table");
    }
    for (const auto& [key, unused] : *table)
    {
        (void)unused;
        if (key.str() != "members")
        {
            return PackageError("PKG0001", "unsupported [workspace] key: " + ShownKey(key.str()));
        }
    }
    const auto* listed = (*table)["members"].as_array();
    if (!listed)
    {
        return PackageError("PKG0001", "[workspace] members must be an array of relative package directories");
    }
    Workspace workspace;
    std::error_code ec;
    workspace.m_Root = Fs::canonical(directory, ec);
    if (ec)
    {
        return PackageError("PKG0002", "cannot resolve directory: " + directory.string());
    }
    workspace.m_VirtualRoot = !k_Data->contains("package");
    if (!workspace.m_VirtualRoot)
    {
        workspace.m_Members.push_back(workspace.m_Root);
    }
    std::set<Fs::path> seen(workspace.m_Members.begin(), workspace.m_Members.end());
    for (size_t k = 0; k < listed->size(); ++k)
    {
        const auto k_Relative = (*listed)[k].value<std::string>();
        const auto k_Where = "[workspace] member " + std::to_string(k + 1);
        if (!k_Relative || k_Relative->empty())
        {
            return PackageError("PKG0001", k_Where + " must be a relative package directory");
        }
        auto member = ContainedPath(workspace.m_Root, *k_Relative);
        if (!member)
        {
            return std::unexpected(member.error());
        }
        const auto k_MemberManifest = ManifestIn(*member);
        if (!k_MemberManifest)
        {
            return PackageError("PKG0002", k_Where + " has no agni.toml");
        }
        auto canonicalMember = Fs::canonical(*member, ec);
        if (ec)
        {
            return PackageError("PKG0002", "cannot resolve directory: " + member->string());
        }
        if (!seen.insert(canonicalMember).second)
        {
            return PackageError("PKG0001", k_Where + " repeats a member or names the workspace root");
        }
        const auto k_MemberDoc = ReadDocument(*k_MemberManifest);
        if (!k_MemberDoc)
        {
            return std::unexpected(k_MemberDoc.error());
        }
        if (k_MemberDoc->contains("workspace"))
        {
            return PackageError("PKG0001", k_Where + " declares its own [workspace]; workspaces do not nest");
        }
        workspace.m_Members.push_back(std::move(canonicalMember));
    }
    if (workspace.m_Members.empty())
    {
        return PackageError("PKG0001", "a [workspace] without its own [package] needs at least one member");
    }
    return std::optional<Workspace>{std::move(workspace)};
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

auto LocateGitPackage(const Fs::path& checkout, const std::string& packageName, const std::string& url)
    -> std::expected<Fs::path, Error>
{
    std::vector<Fs::path> matches;
    const auto k_CheckManifest = [&](const Fs::path& dir, const Fs::path& manifest) -> std::expected<void, Error>
    {
        const auto k_Data = ReadDocument(manifest);
        if (!k_Data)
        {
            return std::unexpected(k_Data.error());
        }
        if (const auto* pkg = (*k_Data)["package"].as_table())
        {
            const auto k_Name = (*pkg)["name"].value<std::string>();
            if (k_Name && *k_Name == packageName)
            {
                std::error_code ec;
                auto canonical = Fs::canonical(dir, ec);
                if (ec)
                {
                    return PackageError("PKG0002", "cannot resolve directory: " + dir.string());
                }
                matches.push_back(std::move(canonical));
            }
        }
        return {};
    };
    const auto k_RootManifest = ManifestIn(checkout);
    std::optional<toml::table> rootData;
    if (k_RootManifest)
    {
        auto doc = ReadDocument(*k_RootManifest);
        if (!doc)
        {
            return std::unexpected(doc.error());
        }
        rootData = std::move(*doc);
    }
    if (rootData && rootData->contains("workspace"))
    {
        const auto k_Ws = WorkspaceAt(checkout);
        if (!k_Ws)
        {
            return std::unexpected(k_Ws.error());
        }
        if (*k_Ws)
        {
            for (const auto& member : (*k_Ws)->m_Members)
            {
                if (const auto k_M = ManifestIn(member))
                {
                    if (auto ok = k_CheckManifest(member, *k_M); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                }
            }
        }
    }
    else
    {
        struct Entry
        {
            Fs::path m_Dir;
            unsigned m_Depth;
        };
        std::vector<Entry> work{{checkout, 0}};
        size_t seenManifests = 0;
        while (!work.empty())
        {
            auto [dir, depth] = std::move(work.back());
            work.pop_back();
            if (const auto k_M = ManifestIn(dir))
            {
                if (++seenManifests > 256)
                {
                    std::string msg = "git repository ";
                    msg += url;
                    msg += " exceeds 256 package manifests while searching for '";
                    msg += packageName;
                    msg += '\'';
                    return PackageError("PKG0001", msg);
                }
                if (auto ok = k_CheckManifest(dir, *k_M); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            if (depth >= 8)
            {
                continue;
            }
            std::error_code ec;
            std::vector<Fs::path> children;
            for (auto it = Fs::directory_iterator(dir, ec); !ec && it != Fs::directory_iterator(); it.increment(ec))
            {
                const auto k_St = it->symlink_status(ec);
                if (ec || k_St.type() != Fs::file_type::directory)
                {
                    continue;
                }
                const auto k_Name = it->path().filename().string();
                if (k_Name.starts_with('.') || UnownedDirectories().contains(k_Name) || k_Name == "tests" ||
                    k_Name == "examples")
                {
                    continue;
                }
                children.push_back(it->path());
            }
            std::sort(children.rbegin(), children.rend());
            for (auto& child : children)
            {
                work.push_back({std::move(child), depth + 1});
            }
        }
    }
    if (matches.empty())
    {
        return PackageError("PKG0001", "git repository " + url + " contains no package named '" + packageName + "'");
    }
    if (matches.size() > 1)
    {
        return PackageError("PKG0001",
                            "git repository " + url + " contains multiple packages named '" + packageName + "'");
    }
    return matches.front();
}

} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{
namespace
{

// The workspace the package at `root` belongs to: its own `[workspace]`, else
// the nearest ancestor manifest with a `[workspace]`, when that one lists it
// (an unlisted package stays standalone, with its own lock). An ancestor
// manifest that is broken (bad TOML, a bad
// `[workspace]`) fails only a package it may list; for any other package it is
// someone else's file (PK.1 review): see `broken_ancestor`.
enum class BrokenAncestor
{
    MayList,
    NotAWorkspace,
    ListsOthers
};

auto BrokenAncestor(const Fs::path& ancestor, const Fs::path& root) -> BrokenAncestor
{
    const auto k_Manifest = ManifestIn(ancestor);
    if (!k_Manifest)
    {
        return BrokenAncestor::NotAWorkspace;
    }
    auto data = ReadDocument(*k_Manifest);
    if (!data)
    {
        // Unparsable: only a file that mentions a workspace could have been meant
        // as one.
        const auto k_Input = ReadBounded(*k_Manifest, MetadataSizeLimit());
        return k_Input.m_Status == BoundedRead::Status::Ok && k_Input.m_Text.find("workspace") == std::string::npos
                   ? BrokenAncestor::NotAWorkspace
                   : BrokenAncestor::MayList;
    }
    const auto* listed = (*data)["workspace"]["members"].as_array();
    if (!listed)
    {
        return BrokenAncestor::MayList; // no member list to read
    }
    for (const auto& item : *listed)
    {
        const auto k_Relative = item.value<std::string>();
        std::error_code error;
        if (!k_Relative ||
            (!k_Relative->empty() && Fs::weakly_canonical(ancestor / *k_Relative, error) == root && !error))
        {
            return BrokenAncestor::MayList;
        }
    }
    return BrokenAncestor::ListsOthers;
}

auto WorkspaceOf(const Fs::path& root) -> std::expected<std::optional<Workspace>, Error>
{
    auto own = WorkspaceAt(root);
    if (!own)
    {
        return std::unexpected(own.error());
    }
    if (*own)
    {
        return own;
    }
    for (auto at = root.parent_path();; at = at.parent_path())
    {
        auto found = WorkspaceAt(at);
        if (!found)
        {
            switch (BrokenAncestor(at, root))
            {
            case BrokenAncestor::MayList:
                return std::unexpected(found.error());
            case BrokenAncestor::ListsOthers:
                return std::optional<Workspace>{std::nullopt}; // the nearest workspace decides, as for a valid
                                                               // one
            case BrokenAncestor::NotAWorkspace:
                break;
            }
        }
        else if (*found)
        {
            const auto& members = (*found)->m_Members;
            if (std::find(members.begin(), members.end(), root) != members.end())
            {
                return found;
            }
            return std::optional<Workspace>{std::nullopt};
        }
        if (!at.has_relative_path() || at == at.parent_path())
        {
            return std::optional<Workspace>{std::nullopt};
        }
    }
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

auto FindLockScope(const Fs::path& root, const Fs::path& logicalRoot) -> std::expected<LockScope, Error>
{
    auto workspace = WorkspaceOf(root);
    if (!workspace)
    {
        return std::unexpected(workspace.error());
    }
    LockScope scope{std::move(*workspace), root, {}, {}, {}};
    const Fs::path k_EffLogical = logicalRoot.empty() ? NormalizeLogical(root) : NormalizeLogical(logicalRoot);
    if (!scope.m_Workspace)
    {
        scope.m_LogicalRoot = k_EffLogical;
        return scope;
    }
    scope.m_Root = scope.m_Workspace->m_Root;
    scope.m_Members = scope.m_Workspace->m_Members;
    Fs::path wsLogical = NormalizeLogical(scope.m_Root);
    if (scope.m_Root == root)
    {
        wsLogical = k_EffLogical;
    }
    else if (k_EffLogical != NormalizeLogical(root))
    {
        size_t steps = 0;
        for (Fs::path p = root; p != scope.m_Root && p != p.parent_path(); p = p.parent_path())
        {
            ++steps;
        }
        Fs::path candidate = k_EffLogical;
        for (size_t s = 0; s < steps && candidate != candidate.parent_path(); ++s)
        {
            candidate = candidate.parent_path();
        }
        std::error_code ec;
        if (Fs::canonical(candidate, ec) == scope.m_Root && !ec)
        {
            wsLogical = NormalizeLogical(candidate);
        }
    }
    scope.m_LogicalRoot = wsLogical;
    for (const auto& m : scope.m_Members)
    {
        const auto k_Rel = m.lexically_relative(scope.m_Root);
        scope.m_LogicalMembers.push_back(k_Rel.empty() ? NormalizeLogical(m) : NormalizeLogical(wsLogical / k_Rel));
    }
    return scope;
}

// The graph one command sees: in a workspace, the member at `root` as entry and
// only what it reaches (other members are not built); at a virtual root, the
// whole workspace (fetch only). Narrows `graph` in place (Graph is copy-only:
// see project.hpp).
void MemberView(Graph& graph, const Fs::path& root, const LockScope& scope)
{
    if (!scope.m_Workspace)
    {
        return;
    }
    const auto& members = scope.m_Members;
    const auto k_At = std::find(members.begin(), members.end(), root);
    if (k_At == members.end())
    {
        graph.m_VirtualRoot = true;
        return;
    }
    graph.m_Entry = graph.m_Members.at(static_cast<size_t>(k_At - members.begin()));
    std::set<std::string> reached{graph.m_Entry};
    for (std::vector<std::string> work{graph.m_Entry}; !work.empty();)
    {
        const auto k_Id = work.back();
        work.pop_back();
        for (const auto& [k_Alias, k_Target] : graph.m_Packages.at(k_Id).m_Dependencies)
        {
            (void)k_Alias;
            if (reached.insert(k_Target).second)
            {
                work.push_back(k_Target);
            }
        }
    }
    const auto k_Unreachable = [&](const auto& item)
    {
        return !reached.contains(item.first);
    };
    std::erase_if(graph.m_Packages, k_Unreachable);
    std::erase_if(graph.m_ProjectInputs, k_Unreachable);
}

auto RefuseVirtualRoot(const LockScope& scope, const Fs::path& root, const char* command) -> std::expected<void, Error>
{
    if (scope.m_Workspace && scope.m_Workspace->m_VirtualRoot && root == scope.m_Workspace->m_Root)
    {
        const auto k_Manifest = ManifestIn(root);
        const std::string k_Mname = k_Manifest ? k_Manifest->filename().string() : std::string("agni.toml");
        return PackageError("PKG0001", std::string(command) +
                                           " needs a package; run it in a workspace member (--manifest-path "
                                           "MEMBER/" +
                                           k_Mname + ")");
    }
    return {};
}

} // namespace Agni::Project::Internal

namespace Agni::Project
{

auto TryVirtualWorkspaceRoot(const Fs::path& root) -> std::expected<bool, Error>
{
    const auto k_Workspace = Internal::WorkspaceOf(root);
    if (!k_Workspace)
    {
        return std::unexpected(k_Workspace.error());
    }
    return *k_Workspace && (*k_Workspace)->m_VirtualRoot && root == (*k_Workspace)->m_Root;
}

} // namespace Agni::Project
