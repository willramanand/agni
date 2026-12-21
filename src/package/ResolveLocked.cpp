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

#include "git_source.hpp"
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
#include "registry_source.hpp"
#include "support/ToolName.hpp"
#include "target.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {
namespace fs = std::filesystem;
namespace {

// One `[[packages]]` row of agni.lock, checked without touching the package it
// names.
struct LockedEntry {
  std::string id, name, version, declaration, path;
  std::string git, rev, checksum, subdir;  // RF2.c PK.1 & G0.1
  std::vector<std::string> git_tags, git_branches;
  std::string registry, archive_sha256;  // G0.2
  fs::path selected;  // weakly canonical root / path (git/registry: empty until
                      // loaded)
  fs::path
      logical_selected;  // un-dereferenced logical path for non-git path rows
  std::map<std::string, std::string> edges;
};

// `lock_fingerprint` spelling: two unpadded lowercase hex FNV-64 values (2..32
// digits).
bool LockDigest(std::string_view value) {
  return value.size() >= 2 && value.size() <= 32 &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

bool SameRootName(const fs::path& left, const fs::path& right) {
#ifdef _WIN32
  // Drive letters and UNC server names are case-insensitive (`c:` is the
  // project's `C:`), and
  // `//server` is the same root as `\\server`: fold case and separators before
  // comparing.
  const auto& a = left.native();
  const auto& b = right.native();
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](auto x, auto y) {
           const auto fold = [](auto c) {
             if (c == '/') {
               return static_cast<decltype(c)>('\\');
             }
             return c >= 'A' && c <= 'Z'
                        ? static_cast<decltype(c)>(c - 'A' + 'a')
                        : c;
           };
           return fold(x) == fold(y);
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
std::expected<fs::path, Error> LockedPath(const fs::path& root,
                                           const std::string& path) {
  if (path.empty() || path.find('\0') != std::string::npos) {
    return PackageError("PKG0007", "invalid locked package path");
  }
  const fs::path recorded(path);
  const bool allowed =
      !recorded.has_root_path() ||
      (recorded.is_absolute() &&
       !SameRootName(recorded.root_name(), root.root_name()));
  if (!allowed) {
    return PackageError(
        "PKG0007",
        "locked package paths must be relative to the project: " + path);
  }
  const fs::path target = recorded.has_root_path()
                              ? recorded
                              : NormalizeLogical(root / recorded);
  std::error_code ec;
  auto selected = fs::weakly_canonical(target, ec);
  if (ec) {
    return PackageError("PKG0007", "invalid locked package path");
  }
  return selected;
}

}  // namespace
}  // namespace Agni::project::internal

namespace Agni::project::internal {

// Audit #13: every lock entry is validated (fields, digests, paths) and reached
// from the root over the lock's own edges before any package is loaded. Loading
// then walks from the root and opens a package only when a loaded manifest
// declares its path, so a lock can never make the tool read a directory the
// manifests do not name; any mismatch is a stale lock. `members` (D-B20): the
// canonical member roots of the workspace at `root`, in manifest order (empty:
// a single package at `root`). A lock of the other shape, or naming other
// members, is stale.
std::expected<std::optional<Graph>, Error> ReadLockedGraph(
    GitFetch git_fetch, const fs::path& root, const toml::table& data,
    const std::vector<fs::path>& members, const fs::path& logical_root,
    bool locked, bool offline) {
  const fs::path eff_logical_root = logical_root.empty()
                                        ? NormalizeLogical(root)
                                        : NormalizeLogical(logical_root);
  const auto* nodes = data["packages"].as_array();
  // No count cap for current locks: the lock is bounded by MetadataSizeLimit()
  // bytes (on read and write), and the package graph it records has no size
  // limit.
  if (!nodes || nodes->empty()) {
    return PackageError("PKG0007",
                        "lock requires at least one package selection");
  }
  for (const auto& [key, unused] : data) {
    (void)unused;
    if (key.str() != "format_version" && key.str() != "root" &&
        key.str() != "members" && key.str() != "packages" &&
        key.str() != "c_import" && key.str() != "c_source" &&
        key.str() != "link_library") {
      return PackageError("PKG0007",
                          "unsupported lock metadata: " + ShownKey(key.str()));
    }
  }
  std::vector<std::string> roots;
  if (members.empty()) {
    if (data.contains("members")) {
      return std::optional<Graph>{};
    }
    auto root_id = RequireString(data, "root");
    if (!root_id) return std::unexpected(root_id.error());
    roots.push_back(std::move(*root_id));
  } else {
    if (data.contains("root")) {
      return std::optional<Graph>{};
    }
    const auto* listed = data["members"].as_array();
    if (!listed) {
      return PackageError(
          "PKG0007", "lock members must be an array of package identities");
    }
    for (const auto& node : *listed) {
      const auto id = node.value<std::string>();
      if (!id) {
        return PackageError(
            "PKG0007", "lock members must be an array of package identities");
      }
      roots.push_back(*id);
    }
    if (roots.size() != members.size()) {
      return std::optional<Graph>{};
    }
  }
  const int64_t fmt_ver = data["format_version"].value_or(int64_t{0});
  const auto& entry = roots.front();
  std::map<std::string, LockedEntry> entries;
  std::set<fs::path> paths;
  std::set<std::tuple<std::string, std::string, std::string>> git_sources;
  std::set<std::pair<std::string, std::string>> reg_sources;
  for (const auto& node : *nodes) {
    const auto* selection = node.as_table();
    const auto source = selection
                            ? (*selection)["source"].value_or(std::string{})
                            : std::string{};
    if (source != "path" && source != "git" && source != "registry") {
      return PackageError(
          "PKG0901",
          "only locked path, git, and registry sources are implemented");
    }
    const bool from_git = source == "git";
    const bool from_registry = source == "registry";
    if (from_registry && fmt_ver != kLockRegistryFormatVersion) {
      return PackageError(
          "PKG0007",
          "locked registry dependencies require format_version = 4");
    }
    static const std::set<std::string_view> kPathFields = {
        "id",   "name",        "version",      "source",
        "path", "declaration", "dependencies", "features"};
    static const std::set<std::string_view> kGitFields = {
        "id",     "name",     "version",     "source",       "git",
        "rev",    "checksum", "declaration", "dependencies", "features",
        "subdir", "tag",      "tags",        "branch",       "branches"};
    static const std::set<std::string_view> kRegFields = {
        "id",           "name",           "version",  "source",
        "registry",     "archive_sha256", "checksum", "declaration",
        "dependencies", "features"};
    const auto& allowed_fields = from_registry ? kRegFields
                                 : from_git    ? kGitFields
                                               : kPathFields;
    for (const auto& [key, unused] : *selection) {
      (void)unused;
      if (!allowed_fields.contains(key.str())) {
        return PackageError("PKG0007", "unsupported locked package metadata");
      }
    }
    // H5.3a slice 2 trust boundary (a checked-in lock may be hostile):
    // `features` is a bounded array of feature-name spellings; the value is
    // never echoed. Whether it matches the manifests' resolution is the
    // locked_graph comparison below.
    if (selection->contains("features")) {
      const auto* names = (*selection)["features"].as_array();
      if (!names || names->size() > Agni::max_build_features ||
          !std::all_of(names->begin(), names->end(),
                       [](const toml::node& name) {
                         const auto* text = name.as_string();
                         return text && Agni::valid_build_name(text->get());
                       })) {
        return PackageError("PKG0007",
                            "locked package features must be an array of at "
                            "most " +
                                std::to_string(Agni::max_build_features) +
                                " feature names");
      }
    }
    // Filled in place: a moved LockedEntry would instantiate its implicit move
    // constructor, which can throw under MSVC (std::map's move constructor
    // allocates a head node).
    const auto id = RequireString(*selection, "id");
    if (!id) return std::unexpected(id.error());
    const auto [slot, inserted] = entries.try_emplace(*id);
    if (!inserted) {
      return PackageError("PKG0007", "duplicate locked package identity");
    }
    auto& row = slot->second;
    row.id = *id;
    auto f_name = RequireString(*selection, "name");
    if (!f_name) return std::unexpected(f_name.error());
    auto f_version = RequireString(*selection, "version");
    if (!f_version) return std::unexpected(f_version.error());
    auto f_decl = RequireString(*selection, "declaration");
    if (!f_decl) return std::unexpected(f_decl.error());
    row.name = std::move(*f_name);
    row.version = std::move(*f_version);
    row.declaration = std::move(*f_decl);
    if (from_git) {
      // RF2.c PK.1 trust boundary: a checked-in lock may be hostile. The URL /
      // rev pass the manifest's checks and the checksum is a BLAKE3 hex digest;
      // nothing is fetched until a loaded manifest declares this (url, rev)
      // (the load walk below).
      auto f_git = RequireString(*selection, "git");
      if (!f_git) return std::unexpected(f_git.error());
      auto f_rev = RequireString(*selection, "rev");
      if (!f_rev) return std::unexpected(f_rev.error());
      auto f_sum = RequireString(*selection, "checksum");
      if (!f_sum) return std::unexpected(f_sum.error());
      row.git = std::move(*f_git);
      row.rev = std::move(*f_rev);
      row.checksum = std::move(*f_sum);
      if (!valid_git_url(row.git) || !valid_git_rev(row.rev) ||
          !ValidLockChecksum(row.checksum)) {
        return PackageError("PKG0007",
                            "invalid locked git source: " + ShownKey(row.id));
      }
      // `subdir`: a package nested in a multi-package repository (absent at its
      // root).
      if (selection->contains("subdir")) {
        auto f_sub = RequireString(*selection, "subdir");
        if (!f_sub) return std::unexpected(f_sub.error());
        row.subdir = std::move(*f_sub);
        if (!LockedSubdir(row.subdir)) {
          return PackageError("PKG0007",
                              "invalid locked git subdirectory: " +
                                  ShownKey(row.id));
        }
      }
      const std::string tag_err = "invalid locked git tag: " + ShownKey(row.id);
      auto tags = ReadLockGitRefs(*selection, "tag", "tags", tag_err.c_str());
      if (!tags) return std::unexpected(tags.error());
      row.git_tags = std::move(*tags);
      const std::string branch_err =
          "invalid locked git branch: " + ShownKey(row.id);
      auto branches =
          ReadLockGitRefs(*selection, "branch", "branches", branch_err.c_str());
      if (!branches) return std::unexpected(branches.error());
      row.git_branches = std::move(*branches);
      if (!git_sources.insert({row.git, row.rev, row.subdir}).second) {
        return PackageError("PKG0007",
                            "the lock duplicates one git package source");
      }
    } else if (from_registry) {
      auto f_reg = RequireString(*selection, "registry");
      if (!f_reg) return std::unexpected(f_reg.error());
      auto f_sha = RequireString(*selection, "archive_sha256");
      if (!f_sha) return std::unexpected(f_sha.error());
      auto f_sum = RequireString(*selection, "checksum");
      if (!f_sum) return std::unexpected(f_sum.error());
      row.registry = std::move(*f_reg);
      row.archive_sha256 = std::move(*f_sha);
      row.checksum = std::move(*f_sum);
      if (!valid_registry_url(row.registry) ||
          !ValidLockChecksum(row.archive_sha256) ||
          !ValidLockChecksum(row.checksum) || !parse_semver(row.version)) {
        return PackageError("PKG0007", "invalid locked registry source: " +
                                           ShownKey(row.id));
      }
      if (!reg_sources.insert({row.registry, row.name}).second) {
        return PackageError("PKG0007",
                            "the lock duplicates one registry package source");
      }
    } else {
      auto f_path = RequireString(*selection, "path");
      if (!f_path) return std::unexpected(f_path.error());
      row.path = std::move(*f_path);
    }
    if (!row.id.starts_with("p_") ||
        !LockDigest(std::string_view(row.id).substr(2))) {
      return PackageError("PKG0007", "invalid locked package identity: " +
                                         ShownKey(row.id));
    }
    if (!LockDigest(row.declaration)) {
      return PackageError("PKG0007", "invalid locked declaration digest: " +
                                         ShownKey(row.id));
    }
    if (!from_git && !from_registry) {
      auto selected = LockedPath(eff_logical_root, row.path);
      if (!selected) return std::unexpected(selected.error());
      row.selected = std::move(*selected);
      if (!paths.insert(row.selected).second) {
        return PackageError("PKG0007",
                            "the lock duplicates one local package source");
      }
      const fs::path recorded(row.path);
      if (recorded.has_root_path()) {
        row.logical_selected = row.selected;
      } else {
        row.logical_selected = NormalizeLogical(eff_logical_root / recorded);
        if (row.logical_selected.lexically_relative(eff_logical_root).empty()) {
          row.logical_selected = row.selected;
        }
      }
    }
    const auto* dependencies = (*selection)["dependencies"].as_table();
    if (!dependencies) {
      return PackageError("PKG0007", "locked dependency edges must be a table");
    }
    for (const auto& [alias, target] : *dependencies) {
      auto selected = target.value<std::string>();
      if (!ValidAlias(std::string(alias.str())) || !selected) {
        return PackageError("PKG0007", "invalid locked dependency edge");
      }
      row.edges.emplace(alias.str(), *selected);
    }
  }
  for (size_t k = 0; k < roots.size(); ++k) {
    const auto& selects = members.empty() ? root : members[k];
    if (!entries.contains(roots[k]) || !entries.at(roots[k]).git.empty() ||
        !entries.at(roots[k]).registry.empty() ||
        entries.at(roots[k]).selected != selects) {
      if (!members.empty()) {
        return std::optional<Graph>{};  // the workspace's member list changed
                                        // since the lock was written
      }
      return PackageError("PKG0007",
                          "lock root does not select the current project");
    }
  }
  // Reachability over the lock alone (no package loaded yet).
  std::set<std::string> reached(roots.begin(), roots.end());
  for (std::vector<std::string> work = roots; !work.empty();) {
    const auto id = work.back();
    work.pop_back();
    for (const auto& [alias, target] : entries.at(id).edges) {
      (void)alias;
      if (!entries.contains(target)) {
        return PackageError(
            "PKG0007",
            "lock refers to an unavailable package identity: " + target);
      }
      if (reached.insert(target).second) {
        work.push_back(target);
      }
    }
  }
  if (reached.size() != entries.size()) {
    for (const auto& [id, unused] : entries) {
      (void)unused;
      if (!reached.contains(id)) {
        return PackageError(
            "PKG0007",
            "lock contains a package unreachable from its root: " + id);
      }
    }
  }
  Graph graph;
  graph.root = root;
  graph.logical_root = eff_logical_root;
  graph.entry = entry;
  if (!members.empty()) {
    graph.members = roots;
  }
  std::set<std::string> queued(roots.begin(), roots.end());
  for (std::vector<std::string> work = roots; !work.empty();) {
    const auto id = work.back();
    work.pop_back();
    auto& row = entries.at(id);
    if (!row.git.empty()) {
      // RF2.c PK.1: the checkout's content must be what the lock pins, checked
      // before any file of it (its manifest included) is read.
      const auto checkout = try_git_checkout(row.git, row.rev, git_fetch);
      if (!checkout) return std::unexpected(checkout.error());
      if (git_origin(*checkout)->checksum != row.checksum) {
        return PackageError(
            "PKG0007",
            "git dependency content does not match its lockfile checksum: " +
                row.git + " " + row.rev);
      }
      if (row.subdir.empty()) {
        row.selected = *checkout;
      } else {
        auto contained = ContainedPath(*checkout, row.subdir);
        if (!contained) return std::unexpected(contained.error());
        row.selected = std::move(*contained);
      }
      row.logical_selected = row.selected;
      std::error_code missing;
      if (!fs::is_directory(row.selected, missing)) {
        return PackageError("PKG0007",
                            "locked git subdirectory is not in the checkout: " +
                                ShownKey(row.id));
      }
    } else if (!row.registry.empty()) {
      const auto cfg = try_resolve_registry_config(
          root, row.registry, git_fetch == GitFetch::offline,
          git_fetch == GitFetch::allowed);
      if (!cfg) return std::unexpected(cfg.error());
      const auto checkout =
          try_registry_checkout(*cfg, row.name, row.version, row.archive_sha256,
                                row.checksum, git_fetch);
      if (!checkout) return std::unexpected(checkout.error());
      if (registry_origin(*checkout)->checksum != row.checksum) {
        return PackageError(
            "PKG0007",
            "registry dependency content does not match its lockfile "
            "checksum: " +
                row.name + " " + row.version);
      }
      row.selected = *checkout;
      row.logical_selected = *checkout;
      const auto cached_idx = try_read_cached_sparse_index(*cfg, row.name);
      if (!cached_idx) return std::unexpected(cached_idx.error());
      for (const auto& iv : *cached_idx) {
        if (iv.vers == row.version && iv.yanked) {
          graph.warnings.push_back("locked registry package '" + row.name +
                                   "' " + row.version + " is yanked");
          break;
        }
      }
    }
    bool stale = false;
    const GitResolverFn resolver =
        [&](const std::string&, const std::string& alias,
            const GitDepSpec& spec)
        -> std::expected<std::optional<GitResolvedChoice>, Error> {
      const auto edge = row.edges.find(alias);
      if (edge == row.edges.end()) {
        stale = true;
        return std::optional<GitResolvedChoice>{std::nullopt};
      }
      const auto& target = entries.at(edge->second);
      const auto has_tag = [&](const std::string& t) {
        return std::find(target.git_tags.begin(), target.git_tags.end(), t) !=
               target.git_tags.end();
      };
      const auto has_branch = [&](const std::string& b) {
        return std::find(target.git_branches.begin(), target.git_branches.end(),
                         b) != target.git_branches.end();
      };
      std::string matched_version_tag;
      if (!spec.version.empty()) {
        const std::string& pkg_hint =
            spec.package.empty() ? target.name : spec.package;
        const bool pkg_only =
            has_package_semver_tags(target.git_tags, pkg_hint);
        if (!spec.package.empty()) {
          for (const auto& t : target.git_tags) {
            if (tag_matches_semver_reqs(t, {spec.version}, pkg_hint,
                                        pkg_only)) {
              matched_version_tag = t;
              break;
            }
          }
        } else {
          const auto sub_base = git_subdir_basename(spec.subdir);
          if (!sub_base.empty()) {
            for (const auto& t : target.git_tags) {
              if (tag_matches_semver_reqs(t, {spec.version}, sub_base, true)) {
                matched_version_tag = t;
                break;
              }
            }
          }
          if (matched_version_tag.empty()) {
            for (const auto& t : target.git_tags) {
              if (tag_matches_semver_reqs(t, {spec.version}, "", false)) {
                matched_version_tag = t;
                break;
              }
            }
          }
          if (matched_version_tag.empty()) {
            for (const auto& t : target.git_tags) {
              if (tag_matches_semver_reqs(t, {spec.version}, pkg_hint,
                                          pkg_only)) {
                matched_version_tag = t;
                break;
              }
            }
          }
        }
      }
      if (target.git != spec.url ||
          (spec.package.empty() && target.subdir != spec.subdir) ||
          (!spec.rev.empty() && !target.rev.starts_with(spec.rev)) ||
          (!spec.tag.empty() && !has_tag(spec.tag)) ||
          (!spec.branch.empty() && !has_branch(spec.branch)) ||
          (!spec.version.empty() && matched_version_tag.empty()) ||
          (!spec.package.empty() && target.name != spec.package)) {
        stale = true;
        return std::optional<GitResolvedChoice>{std::nullopt};
      }
      return std::optional<GitResolvedChoice>{
          GitResolvedChoice{target.rev, target.subdir, true,
                            matched_version_tag}};
    };
    const RegistryResolverFn reg_resolver = [&](const std::string&,
                                                const std::string& alias,
                                                const RegistryDepSpec& spec)
        -> std::expected<std::optional<RegistryResolvedChoice>, Error> {
      const auto edge = row.edges.find(alias);
      if (edge == row.edges.end()) {
        stale = true;
        return std::optional<RegistryResolvedChoice>{std::nullopt};
      }
      const auto& target = entries.at(edge->second);
      const auto sv = parse_semver(target.version);
      if (target.registry.empty() || target.registry != spec.registry ||
          target.name != spec.package || !sv ||
          !semver_req_matches(*sv, spec.version)) {
        stale = true;
        return std::optional<RegistryResolvedChoice>{std::nullopt};
      }
      const auto cfg = try_resolve_registry_config(
          root, target.registry, git_fetch == GitFetch::offline,
          git_fetch == GitFetch::allowed);
      if (!cfg) return std::unexpected(cfg.error());
      return std::optional<RegistryResolvedChoice>{RegistryResolvedChoice{
          target.version, target.archive_sha256, target.checksum, *cfg}};
    };
    std::shared_ptr<const ProjectInputs> extension;
    auto package_res = ReadPackage(git_fetch, row.selected, root,
                                   row.logical_selected, eff_logical_root,
                                   nullptr, &resolver, true, &reg_resolver,
                                   &extension);
    if (!package_res) return std::unexpected(package_res.error());
    auto& package = *package_res;
    if (!row.registry.empty() && !stale &&
        (package.name != row.name || package.version != row.version)) {
      return PackageError(
          "PKG0007",
          "locked registry archive manifest identity mismatch: expected " +
              row.name + " " + row.version + ", found " + package.name + " " +
              package.version);
    }
    if (stale || package.id != id || package.name != row.name ||
        package.version != row.version ||
        package.declaration != row.declaration ||
        package.requirements.size() != row.edges.size()) {
      return std::optional<Graph>{};
    }
    for (const auto& [alias, requirement] : package.requirements) {
      const auto edge = row.edges.find(alias);
      if (edge == row.edges.end()) {
        return std::optional<Graph>{};
      }
      const auto& target = entries.at(edge->second);
      // Checked before the target loads: only declared paths are ever opened.
      const bool same_source =
          requirement.is_registry_source
              ? (target.registry == requirement.registry &&
                 target.name == requirement.registry_package &&
                 target.archive_sha256 == requirement.archive_sha256)
          : requirement.git.empty()
              ? (target.git.empty() && target.registry.empty() &&
                 target.selected == requirement.path)
              : (target.git == requirement.git &&
                 target.rev == requirement.rev &&
                 target.subdir == requirement.subdir);
      if (!same_source ||
          (requirement.git.empty() && !requirement.is_registry_source &&
           !requirement.version.empty() &&
           target.version != requirement.version)) {
        return std::optional<Graph>{};
      }
      if (queued.insert(edge->second).second) {
        work.push_back(edge->second);
      }
    }
    package.dependencies = row.edges;
    graph.packages.emplace(id, std::move(package));
    if (extension) {
      graph.project_inputs.emplace(id, std::move(extension));
    }
  }
  std::set<std::string> has_package_selector;
  for (const auto& [pkg_id, pkg] : graph.packages) {
    (void)pkg_id;
    for (const auto& [alias, dep] : pkg.requirements) {
      if (!dep.git.empty() && !dep.git_package.empty()) {
        has_package_selector.insert(pkg.dependencies.at(alias));
      }
    }
  }
  for (auto& [pkg_id, pkg] : graph.packages) {
    (void)pkg_id;
    for (auto& [alias, dep] : pkg.requirements) {
      if (!dep.is_git_source || dep.version.empty() ||
          !dep.git_package.empty()) {
        continue;
      }
      const auto& target_id = pkg.dependencies.at(alias);
      const auto& target_entry = entries.at(target_id);
      const bool use_pkg = has_package_selector.contains(target_id);
      if (use_pkg &&
          !has_package_semver_tags(target_entry.git_tags, target_entry.name)) {
        continue;
      }
      const std::string_view pkg_hint =
          use_pkg ? std::string_view(target_entry.name) : std::string_view{};
      if (tag_matches_semver_reqs(dep.resolved_tag, {dep.version}, pkg_hint,
                                  use_pkg)) {
        continue;
      }
      const auto sub_base = git_subdir_basename(dep.subdir);
      if (!use_pkg && !sub_base.empty() &&
          tag_matches_semver_reqs(dep.resolved_tag, {dep.version}, sub_base,
                                  true)) {
        continue;
      }
      std::string matched_tag;
      if (!use_pkg && !sub_base.empty()) {
        for (const auto& t : target_entry.git_tags) {
          if (tag_matches_semver_reqs(t, {dep.version}, sub_base, true)) {
            matched_tag = t;
            break;
          }
        }
      }
      if (matched_tag.empty()) {
        for (const auto& t : target_entry.git_tags) {
          if (tag_matches_semver_reqs(t, {dep.version}, pkg_hint, use_pkg)) {
            matched_tag = t;
            break;
          }
        }
      }
      if (matched_tag.empty()) {
        return std::optional<Graph>{};
      }
      dep.resolved_tag = std::move(matched_tag);
    }
  }
  PopulateGitPackageSelectors(graph);
  if (auto ok = ValidateCycle(graph); !ok) {
    return std::unexpected(ok.error());
  }
  // D791 / VG G3a: `[[c_import]]` and `[[c_source]]` rows are build outputs,
  // not selections.
  auto selections = data;
  selections.erase("c_import");
  selections.erase("c_source");
  selections.erase("link_library");  // CI.2
  auto encoded = EncodeLock(graph);
  if (!encoded) return std::unexpected(encoded.error());
  if (selections != *encoded) {
    return PackageError(
        "PKG0007",
        "locked metadata is inconsistent with its declared selections");
  }
  if (locked && !offline) {
    std::map<std::pair<std::string, std::string>, std::string> checked_tags;
    for (const auto& [pkg_id, pkg] : graph.packages) {
      (void)pkg_id;
      for (const auto& [alias, req] : pkg.requirements) {
        if (req.git.empty()) {
          continue;
        }
        const auto& target = graph.packages.at(pkg.dependencies.at(alias));
        const std::string tag_name = !req.git_tag.empty()   ? req.git_tag
                                     : !req.version.empty() ? req.resolved_tag
                                                            : std::string{};
        if (tag_name.empty()) {
          continue;
        }
        const auto key = std::pair{req.git, tag_name};
        auto it = checked_tags.find(key);
        if (it == checked_tags.end()) {
          auto remote_rev =
              try_git_resolve_tag(req.git, tag_name, GitFetch::allowed);
          if (!remote_rev) {
            if (remote_rev.error().code == "PKG0002") {
              return PackageError("PKG0007",
                                  "git tag '" + tag_name + "' for " + req.git +
                                      " no longer resolves to locked rev " +
                                      target.rev + "; run " +
                                      std::string(k_ToolName) + " update");
            }
            return std::unexpected(remote_rev.error());
          }
          it = checked_tags.emplace(key, std::move(*remote_rev)).first;
        }
        if (it->second != target.rev) {
          return PackageError("PKG0007",
                              "git tag '" + tag_name + "' for " + req.git +
                                  " moved from " + target.rev + " to " +
                                  it->second + "; run " +
                                  std::string(k_ToolName) +
                                  " update to refresh " +
                                  LockPath(graph.root).filename().string());
        }
      }
    }
  }
  graph.reused_lock = true;
  return std::optional<Graph>{std::move(graph)};
}

}  // namespace Agni::project::internal
