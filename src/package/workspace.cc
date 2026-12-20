#include "package/workspace.h"

#include "project.hpp"
#include "platform/files.h"
#include "toml_include.hpp"
#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "package/diagnostic.h"
#include "package/document.h"
#include "package/paths.h"
#include "source/source_limits.h"
#include <filesystem>
#include <system_error>

namespace crux::project::internal {
namespace {

// The `[workspace]` of the manifest in `directory`, checked: only `members`, each a relative
// directory inside the root (`contained`: no absolute path, no escape through `..` or links)
// holding a agni.toml without its own `[workspace]`, no repeats. Values are never echoed.
std::optional<Workspace> WorkspaceAt(const fs::path& directory) {
    const auto manifest = ManifestIn(directory);
    if (!manifest) {
        return std::nullopt;
    }
    const auto data = ReadDocument(*manifest);
    if (!data.contains("workspace")) {
        return std::nullopt;
    }
    const auto* table = data["workspace"].as_table();
    if (!table) {
        FailPackage("PKG0001", "[workspace] must be a table");
    }
    for (const auto& [key, unused] : *table) {
        (void)unused;
        if (key.str() != "members") {
            FailPackage("PKG0001", "unsupported [workspace] key: " + ShownKey(key.str()));
        }
    }
    const auto* listed = (*table)["members"].as_array();
    if (!listed) {
        FailPackage("PKG0001", "[workspace] members must be an array of relative package directories");
    }
    Workspace workspace;
    workspace.root = fs::canonical(directory);
    workspace.virtual_root = !data.contains("package");
    if (!workspace.virtual_root) {
        workspace.members.push_back(workspace.root);
    }
    std::set<fs::path> seen(workspace.members.begin(), workspace.members.end());
    for (size_t k = 0; k < listed->size(); ++k) {
        const auto relative = (*listed)[k].value<std::string>();
        const auto where = "[workspace] member " + std::to_string(k + 1);
        if (!relative || relative->empty()) {
            FailPackage("PKG0001", where + " must be a relative package directory");
        }
        auto member = ContainedPath(workspace.root, *relative);
        const auto member_manifest = ManifestIn(member);
        if (!member_manifest) {
            FailPackage("PKG0002", where + " has no agni.toml");
        }
        member = fs::canonical(member);
        if (!seen.insert(member).second) {
            FailPackage("PKG0001", where + " repeats a member or names the workspace root");
        }
        if (ReadDocument(*member_manifest).contains("workspace")) {
            FailPackage("PKG0001", where + " declares its own [workspace]; workspaces do not nest");
        }
        workspace.members.push_back(member);
    }
    if (workspace.members.empty()) {
        FailPackage("PKG0001", "a [workspace] without its own [package] needs at least one member");
    }
    return workspace;
}


} // namespace
} // namespace crux::project::internal

namespace crux::project::internal {

fs::path LocateGitPackage(const fs::path& checkout, const std::string& package_name,
                            const std::string& url) {
    std::vector<fs::path> matches;
    const auto check_manifest = [&](const fs::path& dir, const fs::path& manifest) {
        const auto data = ReadDocument(manifest);
        if (const auto* pkg = data["package"].as_table()) {
            const auto name = (*pkg)["name"].value<std::string>();
            if (name && *name == package_name) {
                matches.push_back(fs::canonical(dir));
            }
        }
    };
    const auto root_manifest = ManifestIn(checkout);
    if (root_manifest && ReadDocument(*root_manifest).contains("workspace")) {
        const auto ws = WorkspaceAt(checkout);
        for (const auto& member : ws->members) {
            if (const auto m = ManifestIn(member)) {
                check_manifest(member, *m);
            }
        }
    } else {
        struct Entry {
            fs::path dir;
            unsigned depth;
        };
        std::vector<Entry> work{{checkout, 0}};
        size_t seen_manifests = 0;
        while (!work.empty()) {
            auto [dir, depth] = std::move(work.back());
            work.pop_back();
            if (const auto m = ManifestIn(dir)) {
                if (++seen_manifests > 256) {
                    std::string msg = "git repository ";
                    msg += url;
                    msg += " exceeds 256 package manifests while searching for '";
                    msg += package_name;
                    msg += '\'';
                    FailPackage("PKG0001", msg);
                }
                check_manifest(dir, *m);
            }
            if (depth >= 8) {
                continue;
            }
            std::error_code ec;
            std::vector<fs::path> children;
            for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator();
                 it.increment(ec)) {
                const auto st = it->symlink_status(ec);
                if (ec || st.type() != fs::file_type::directory) {
                    continue;
                }
                const auto name = it->path().filename().string();
                if (name.starts_with('.') || UnownedDirectories().contains(name) ||
                    name == "tests" || name == "examples") {
                    continue;
                }
                children.push_back(it->path());
            }
            std::sort(children.rbegin(), children.rend());
            for (auto& child : children) {
                work.push_back({std::move(child), depth + 1});
            }
        }
    }
    if (matches.empty()) {
        FailPackage("PKG0001",
             "git repository " + url + " contains no package named '" + package_name + "'");
    }
    if (matches.size() > 1) {
        FailPackage("PKG0001",
             "git repository " + url + " contains multiple packages named '" + package_name + "'");
    }
    return matches.front();
}


} // namespace crux::project::internal

namespace crux::project::internal {
namespace {

// The workspace the package at `root` belongs to: its own `[workspace]`, else the nearest
// ancestor manifest with a `[workspace]`, when that one lists it (an unlisted package stays
// standalone, with its own lock). An ancestor manifest that is broken (bad TOML, a bad
// `[workspace]`) fails only a package it may list; for any other package it is someone else's
// file (PK.1 review): see `broken_ancestor`.
enum class BrokenAncestor { may_list, not_a_workspace, lists_others };


BrokenAncestor BrokenAncestor(const fs::path& ancestor, const fs::path& root) {
    const auto manifest = ManifestIn(ancestor);
    if (!manifest) {
        return BrokenAncestor::not_a_workspace;
    }
    toml::table data;
    try {
        data = ReadDocument(*manifest);
    } catch (const Error&) {
        // Unparsable: only a file that mentions a workspace could have been meant as one.
        const auto input = ReadBounded(*manifest, metadata_size_limit());
        return input.status == BoundedRead::kOk && input.text.find("workspace") == std::string::npos
                   ? BrokenAncestor::not_a_workspace
                   : BrokenAncestor::may_list;
    }
    const auto* listed = data["workspace"]["members"].as_array();
    if (!listed) {
        return BrokenAncestor::may_list; // no member list to read
    }
    for (const auto& item : *listed) {
        const auto relative = item.value<std::string>();
        std::error_code error;
        if (!relative || (!relative->empty() &&
                          fs::weakly_canonical(ancestor / *relative, error) == root && !error)) {
            return BrokenAncestor::may_list;
        }
    }
    return BrokenAncestor::lists_others;
}


std::optional<Workspace> WorkspaceOf(const fs::path& root) {
    if (auto own = WorkspaceAt(root)) {
        return own;
    }
    for (auto at = root.parent_path();; at = at.parent_path()) {
        std::optional<Workspace> found;
        try {
            found = WorkspaceAt(at);
        } catch (const Error&) {
            switch (BrokenAncestor(at, root)) {
            case BrokenAncestor::may_list:
                throw;
            case BrokenAncestor::lists_others:
                return std::nullopt; // the nearest workspace decides, as for a valid one
            case BrokenAncestor::not_a_workspace:
                break;
            }
        }
        if (found) {
            const auto& members = found->members;
            if (std::find(members.begin(), members.end(), root) != members.end()) {
                return found;
            }
            return std::nullopt;
        }
        if (!at.has_relative_path() || at == at.parent_path()) {
            return std::nullopt;
        }
    }
}


} // namespace
} // namespace crux::project::internal

namespace crux::project::internal {

LockScope FindLockScope(const fs::path& root, const fs::path& logical_root) {
    LockScope scope{WorkspaceOf(root), root, {}, {}, {}};
    const fs::path eff_logical =
        logical_root.empty() ? NormalizeLogical(root) : NormalizeLogical(logical_root);
    if (!scope.workspace) {
        scope.logical_root = eff_logical;
        return scope;
    }
    scope.root = scope.workspace->root;
    scope.members = scope.workspace->members;
    fs::path ws_logical = NormalizeLogical(scope.root);
    if (scope.root == root) {
        ws_logical = eff_logical;
    } else if (eff_logical != NormalizeLogical(root)) {
        size_t steps = 0;
        for (fs::path p = root; p != scope.root && p != p.parent_path(); p = p.parent_path()) {
            ++steps;
        }
        fs::path candidate = eff_logical;
        for (size_t s = 0; s < steps && candidate != candidate.parent_path(); ++s) {
            candidate = candidate.parent_path();
        }
        std::error_code ec;
        if (fs::canonical(candidate, ec) == scope.root && !ec) {
            ws_logical = NormalizeLogical(candidate);
        }
    }
    scope.logical_root = ws_logical;
    for (const auto& m : scope.members) {
        const auto rel = m.lexically_relative(scope.root);
        scope.logical_members.push_back(rel.empty() ? NormalizeLogical(m)
                                                    : NormalizeLogical(ws_logical / rel));
    }
    return scope;
}


// The graph one command sees: in a workspace, the member at `root` as entry and only what it
// reaches (other members are not built); at a virtual root, the whole workspace (fetch only).
// Narrows `graph` in place (Graph is copy-only: see project.hpp).
void MemberView(Graph& graph, const fs::path& root, const LockScope& scope) {
    if (!scope.workspace) {
        return;
    }
    const auto& members = scope.members;
    const auto at = std::find(members.begin(), members.end(), root);
    if (at == members.end()) {
        graph.virtual_root = true;
        return;
    }
    graph.entry = graph.members.at(static_cast<size_t>(at - members.begin()));
    std::set<std::string> reached{graph.entry};
    for (std::vector<std::string> work{graph.entry}; !work.empty();) {
        const auto id = work.back();
        work.pop_back();
        for (const auto& [alias, target] : graph.packages.at(id).dependencies) {
            (void)alias;
            if (reached.insert(target).second) {
                work.push_back(target);
            }
        }
    }
    const auto unreachable = [&](const auto& item) { return !reached.contains(item.first); };
    std::erase_if(graph.packages, unreachable);
    std::erase_if(graph.project_inputs, unreachable);
}


void RefuseVirtualRoot(const LockScope& scope, const fs::path& root, const char* command) {
    if (scope.workspace && scope.workspace->virtual_root && root == scope.workspace->root) {
        const std::string mname =
            ManifestIn(root) ? ManifestIn(root)->filename().string() : std::string("agni.toml");
        FailPackage("PKG0001", std::string(command) +
                            " needs a package; run it in a workspace member (--manifest-path "
                            "MEMBER/" +
                            mname + ")");
    }
}


} // namespace crux::project::internal

namespace crux::project {

bool virtual_workspace_root(const fs::path& root) {
    const auto workspace = internal::WorkspaceOf(root);
    return workspace && workspace->virtual_root && root == workspace->root;
}


} // namespace crux::project
