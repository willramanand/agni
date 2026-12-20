#include "package/lock_writer.h"

#include "project.hpp"
#include "toml_include.hpp"
#include <algorithm>
#include <cstdint>
#include <tuple>
#include <set>
#include <string>
#include <utility>
#include "package/lock_format.h"
#include "package/paths.h"

namespace crux::project::internal {

toml::table EncodeLock(const Graph& graph) {
    // H5.3a slice 2 (D-H5.6): format 2 records each package's default feature resolution (no
    // CLI choice); a package with none enabled has no `features` row.
    const auto features = resolve_features(graph, {});
    const bool has_registry =
        std::any_of(graph.packages.begin(), graph.packages.end(),
                    [](const auto& kv) { return !kv.second.registry.empty(); });
    const int64_t fmt_version = has_registry ? kLockRegistryFormatVersion : kLockFormatVersion;
    toml::array nodes;
    for (const auto& [id, package] : graph.packages) {
        toml::table dependencies;
        for (const auto& [alias, target] : package.dependencies) {
            dependencies.insert(alias, target);
        }
        toml::table row{{"id", id},
                        {"name", package.name},
                        {"version", package.version},
                        {"declaration", package.declaration},
                        {"dependencies", std::move(dependencies)}};
        if (!package.registry.empty()) {
            row.insert("source", "registry");
            row.insert("registry", package.registry);
            row.insert("archive_sha256", package.archive_sha256);
            row.insert("checksum", package.checksum);
        } else if (package.git.empty()) {
            row.insert("source", "path");
            row.insert("path", PortablePath(package.logical_root, graph.logical_root));
        } else {
            // RF2.c PK.1 & G0.1: the checksum pins the checkout's content (git_source.hpp).
            row.insert("source", "git");
            row.insert("git", package.git);
            row.insert("rev", package.rev);
            row.insert("checksum", package.checksum);
            if (!package.subdir.empty()) {
                row.insert("subdir", package.subdir);
            }
            if (package.git_tags.size() == 1) {
                row.insert("tag", package.git_tags.front());
            } else if (package.git_tags.size() > 1) {
                toml::array tags;
                for (const auto& t : package.git_tags) {
                    tags.push_back(t);
                }
                row.insert("tags", std::move(tags));
            }
            if (package.git_branches.size() == 1) {
                row.insert("branch", package.git_branches.front());
            } else if (package.git_branches.size() > 1) {
                toml::array branches;
                for (const auto& b : package.git_branches) {
                    branches.push_back(b);
                }
                row.insert("branches", std::move(branches));
            }
        }
        if (const auto found = features.find(id); found != features.end()) {
            toml::array names;
            for (const auto& name : found->second) {
                names.push_back(name);
            }
            row.insert("features", std::move(names));
        }
        nodes.push_back(std::move(row));
    }
    if (!graph.members.empty()) {
        // D-B20: a workspace lock names every member instead of one root.
        toml::array members;
        for (const auto& id : graph.members) {
            members.push_back(id);
        }
        return toml::table{{"format_version", fmt_version},
                           {"members", std::move(members)},
                           {"packages", std::move(nodes)}};
    }
    return toml::table{
        {"format_version", fmt_version}, {"root", graph.entry}, {"packages", std::move(nodes)}};
}


// The `id` of each `[[packages]]` row of a lock (untrusted: non-strings skipped; the lock is
// bounded by metadata_size_limit()).
std::set<std::string> LockPackageIds(const toml::table& data) {
    std::set<std::string> ids;
    if (const auto* nodes = data["packages"].as_array()) {
        for (const auto& node : *nodes) {
            const auto* row = node.as_table();
            const auto* id = row ? row->get("id") : nullptr;
            if (id && id->as_string()) {
                ids.insert(id->as_string()->get());
            }
        }
    }
    return ids;
}


// D791: a rewritten lock keeps the build-recorded `[[c_import]]` rows of the old one (checked
// again when the next build reads them).
toml::table WithCImportRows(toml::table fresh, const toml::table& old) {
    if (const auto* rows = old.get("c_import")) {
        fresh.insert("c_import", *rows);
    }
    if (const auto* rows = old.get("c_source")) {
        fresh.insert("c_source", *rows);
    }
    if (const auto* rows = old.get("link_library")) {
        // CI.2 D-CI2-7: a row belongs to one package; a package the new lock no longer holds (a
        // removed member or dependency, a new version) takes its rows along. Malformed rows are
        // carried unchanged so the build's reader still reports them.
        const auto* list = rows->as_array();
        const bool tables = list && std::all_of(list->begin(), list->end(),
                                                [](const auto& node) { return node.is_table(); });
        if (!tables) {
            fresh.insert("link_library", *rows);
        } else {
            const auto ids = LockPackageIds(fresh);
            toml::array kept;
            for (const auto& node : *list) {
                const auto& row = *node.as_table();
                const auto* package = row.get("package");
                if (!package || !package->as_string() ||
                    ids.contains(package->as_string()->get())) {
                    kept.push_back(row);
                }
            }
            if (!kept.empty()) {
                fresh.insert("link_library", std::move(kept));
            }
        }
    }
    return fresh;
}


} // namespace crux::project::internal
