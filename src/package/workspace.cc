#include "package/workspace.h"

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

#include "package/diagnostic.h"
#include "package/discovery.h"
#include "package/document.h"
#include "package/error.h"
#include "package/package_graph.h"
#include "package/paths.h"
#include "platform/files.h"
#include "platform/input_limits.h"
#include "toml_include.hpp"

namespace crux::project {
namespace fs = std::filesystem;
}  // namespace crux::project

namespace crux::project::internal {
namespace {

// The `[workspace]` of the manifest in `directory`, checked: only `members`,
// each a relative directory inside the root (`contained`: no absolute path, no
// escape through `..` or links) holding a agni.toml without its own
// `[workspace]`, no repeats. Values are never echoed.
std::expected<std::optional<Workspace>, Error> WorkspaceAt(
    const fs::path& directory) {
  const auto manifest = ManifestIn(directory);
  if (!manifest) {
    return std::optional<Workspace>{std::nullopt};
  }
  const auto data = ReadDocument(*manifest);
  if (!data) {
    return std::unexpected(data.error());
  }
  if (!data->contains("workspace")) {
    return std::optional<Workspace>{std::nullopt};
  }
  const auto* table = (*data)["workspace"].as_table();
  if (!table) {
    return PackageError("PKG0001", "[workspace] must be a table");
  }
  for (const auto& [key, unused] : *table) {
    (void)unused;
    if (key.str() != "members") {
      return PackageError(
          "PKG0001", "unsupported [workspace] key: " + ShownKey(key.str()));
    }
  }
  const auto* listed = (*table)["members"].as_array();
  if (!listed) {
    return PackageError(
        "PKG0001",
        "[workspace] members must be an array of relative package directories");
  }
  Workspace workspace;
  std::error_code ec;
  workspace.root = fs::canonical(directory, ec);
  if (ec) {
    return PackageError("PKG0002",
                        "cannot resolve directory: " + directory.string());
  }
  workspace.virtual_root = !data->contains("package");
  if (!workspace.virtual_root) {
    workspace.members.push_back(workspace.root);
  }
  std::set<fs::path> seen(workspace.members.begin(), workspace.members.end());
  for (size_t k = 0; k < listed->size(); ++k) {
    const auto relative = (*listed)[k].value<std::string>();
    const auto where = "[workspace] member " + std::to_string(k + 1);
    if (!relative || relative->empty()) {
      return PackageError("PKG0001",
                          where + " must be a relative package directory");
    }
    auto member = ContainedPath(workspace.root, *relative);
    if (!member) {
      return std::unexpected(member.error());
    }
    const auto member_manifest = ManifestIn(*member);
    if (!member_manifest) {
      return PackageError("PKG0002", where + " has no agni.toml");
    }
    auto canonical_member = fs::canonical(*member, ec);
    if (ec) {
      return PackageError("PKG0002",
                          "cannot resolve directory: " + member->string());
    }
    if (!seen.insert(canonical_member).second) {
      return PackageError(
          "PKG0001", where + " repeats a member or names the workspace root");
    }
    const auto member_doc = ReadDocument(*member_manifest);
    if (!member_doc) {
      return std::unexpected(member_doc.error());
    }
    if (member_doc->contains("workspace")) {
      return PackageError(
          "PKG0001",
          where + " declares its own [workspace]; workspaces do not nest");
    }
    workspace.members.push_back(std::move(canonical_member));
  }
  if (workspace.members.empty()) {
    return PackageError(
        "PKG0001",
        "a [workspace] without its own [package] needs at least one member");
  }
  return std::optional<Workspace>{std::move(workspace)};
}

}  // namespace
}  // namespace crux::project::internal

namespace crux::project::internal {

std::expected<fs::path, Error> LocateGitPackage(
    const fs::path& checkout, const std::string& package_name,
    const std::string& url) {
  std::vector<fs::path> matches;
  const auto check_manifest =
      [&](const fs::path& dir,
          const fs::path& manifest) -> std::expected<void, Error> {
    const auto data = ReadDocument(manifest);
    if (!data) {
      return std::unexpected(data.error());
    }
    if (const auto* pkg = (*data)["package"].as_table()) {
      const auto name = (*pkg)["name"].value<std::string>();
      if (name && *name == package_name) {
        std::error_code ec;
        auto canonical = fs::canonical(dir, ec);
        if (ec) {
          return PackageError("PKG0002",
                              "cannot resolve directory: " + dir.string());
        }
        matches.push_back(std::move(canonical));
      }
    }
    return {};
  };
  const auto root_manifest = ManifestIn(checkout);
  std::optional<toml::table> root_data;
  if (root_manifest) {
    auto doc = ReadDocument(*root_manifest);
    if (!doc) {
      return std::unexpected(doc.error());
    }
    root_data = std::move(*doc);
  }
  if (root_data && root_data->contains("workspace")) {
    const auto ws = WorkspaceAt(checkout);
    if (!ws) {
      return std::unexpected(ws.error());
    }
    for (const auto& member : (*ws)->members) {
      if (const auto m = ManifestIn(member)) {
        if (auto ok = check_manifest(member, *m); !ok) {
          return std::unexpected(ok.error());
        }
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
          return PackageError("PKG0001", msg);
        }
        if (auto ok = check_manifest(dir, *m); !ok) {
          return std::unexpected(ok.error());
        }
      }
      if (depth >= 8) {
        continue;
      }
      std::error_code ec;
      std::vector<fs::path> children;
      for (auto it = fs::directory_iterator(dir, ec);
           !ec && it != fs::directory_iterator(); it.increment(ec)) {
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
    return PackageError("PKG0001", "git repository " + url +
                                       " contains no package named '" +
                                       package_name + "'");
  }
  if (matches.size() > 1) {
    return PackageError("PKG0001", "git repository " + url +
                                       " contains multiple packages named '" +
                                       package_name + "'");
  }
  return matches.front();
}

}  // namespace crux::project::internal

namespace crux::project::internal {
namespace {

// The workspace the package at `root` belongs to: its own `[workspace]`, else
// the nearest ancestor manifest with a `[workspace]`, when that one lists it
// (an unlisted package stays standalone, with its own lock). An ancestor
// manifest that is broken (bad TOML, a bad
// `[workspace]`) fails only a package it may list; for any other package it is
// someone else's file (PK.1 review): see `broken_ancestor`.
enum class BrokenAncestor { kMayList, kNotAWorkspace, kListsOthers };

BrokenAncestor BrokenAncestor(const fs::path& ancestor, const fs::path& root) {
  const auto manifest = ManifestIn(ancestor);
  if (!manifest) {
    return BrokenAncestor::kNotAWorkspace;
  }
  auto data = ReadDocument(*manifest);
  if (!data) {
    // Unparsable: only a file that mentions a workspace could have been meant
    // as one.
    const auto input = ReadBounded(*manifest, MetadataSizeLimit());
    return input.status == BoundedRead::kOk &&
                   input.text.find("workspace") == std::string::npos
               ? BrokenAncestor::kNotAWorkspace
               : BrokenAncestor::kMayList;
  }
  const auto* listed = (*data)["workspace"]["members"].as_array();
  if (!listed) {
    return BrokenAncestor::kMayList;  // no member list to read
  }
  for (const auto& item : *listed) {
    const auto relative = item.value<std::string>();
    std::error_code error;
    if (!relative ||
        (!relative->empty() &&
         fs::weakly_canonical(ancestor / *relative, error) == root && !error)) {
      return BrokenAncestor::kMayList;
    }
  }
  return BrokenAncestor::kListsOthers;
}

std::expected<std::optional<Workspace>, Error> WorkspaceOf(
    const fs::path& root) {
  auto own = WorkspaceAt(root);
  if (!own) {
    return std::unexpected(own.error());
  }
  if (*own) {
    return own;
  }
  for (auto at = root.parent_path();; at = at.parent_path()) {
    auto found = WorkspaceAt(at);
    if (!found) {
      switch (BrokenAncestor(at, root)) {
        case BrokenAncestor::kMayList:
          return std::unexpected(found.error());
        case BrokenAncestor::kListsOthers:
          return std::optional<Workspace>{
              std::nullopt};  // the nearest workspace decides, as for a valid
                              // one
        case BrokenAncestor::kNotAWorkspace:
          break;
      }
    } else if (*found) {
      const auto& members = (*found)->members;
      if (std::find(members.begin(), members.end(), root) != members.end()) {
        return found;
      }
      return std::optional<Workspace>{std::nullopt};
    }
    if (!at.has_relative_path() || at == at.parent_path()) {
      return std::optional<Workspace>{std::nullopt};
    }
  }
}

}  // namespace
}  // namespace crux::project::internal

namespace crux::project::internal {

std::expected<LockScope, Error> FindLockScope(const fs::path& root,
                                               const fs::path& logical_root) {
  auto workspace = WorkspaceOf(root);
  if (!workspace) {
    return std::unexpected(workspace.error());
  }
  LockScope scope{std::move(*workspace), root, {}, {}, {}};
  const fs::path eff_logical = logical_root.empty()
                                   ? NormalizeLogical(root)
                                   : NormalizeLogical(logical_root);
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
    for (fs::path p = root; p != scope.root && p != p.parent_path();
         p = p.parent_path()) {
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
    scope.logical_members.push_back(
        rel.empty() ? NormalizeLogical(m) : NormalizeLogical(ws_logical / rel));
  }
  return scope;
}

// The graph one command sees: in a workspace, the member at `root` as entry and
// only what it reaches (other members are not built); at a virtual root, the
// whole workspace (fetch only). Narrows `graph` in place (Graph is copy-only:
// see project.hpp).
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
  const auto unreachable = [&](const auto& item) {
    return !reached.contains(item.first);
  };
  std::erase_if(graph.packages, unreachable);
  std::erase_if(graph.project_inputs, unreachable);
}

std::expected<void, Error> RefuseVirtualRoot(const LockScope& scope,
                                             const fs::path& root,
                                             const char* command) {
  if (scope.workspace && scope.workspace->virtual_root &&
      root == scope.workspace->root) {
    const std::string mname = ManifestIn(root)
                                  ? ManifestIn(root)->filename().string()
                                  : std::string("agni.toml");
    return PackageError(
        "PKG0001",
        std::string(command) +
            " needs a package; run it in a workspace member (--manifest-path "
            "MEMBER/" +
            mname + ")");
  }
  return {};
}

}  // namespace crux::project::internal

namespace crux::project {

std::expected<bool, Error> TryVirtualWorkspaceRoot(const fs::path& root) {
  const auto workspace = internal::WorkspaceOf(root);
  if (!workspace) {
    return std::unexpected(workspace.error());
  }
  return *workspace && (*workspace)->virtual_root &&
         root == (*workspace)->root;
}

// Wave R6: remove once cli/lsp switch to Try*
bool VirtualWorkspaceRoot(const fs::path& root) {
  auto result = TryVirtualWorkspaceRoot(root);
  if (!result) {
    throw result.error();
  }
  return *result;
}

}  // namespace crux::project
