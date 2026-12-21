#include "package/LockWriter.hpp"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <set>
#include <string>
#include <tuple>
#include <utility>

#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/LockFormat.hpp"
#include "package/PackageGraph.hpp"
#include "package/Paths.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

auto EncodeLock(const Graph& graph) -> std::expected<toml::table, Error>
{
    // H5.3a slice 2 (D-H5.6): format 2 records each package's default feature
    // resolution (no CLI choice); a package with none enabled has no `features`
    // row.
    const auto k_FeaturesRes = TryResolveFeatures(graph, {});
    if (!k_FeaturesRes)
    {
        return std::unexpected(k_FeaturesRes.error());
    }
    const auto& features = *k_FeaturesRes;
    const bool k_HasRegistry = std::any_of(graph.m_Packages.begin(), graph.m_Packages.end(),
                                           [](const auto& kv)
                                           {
                                               return !kv.second.m_Registry.empty();
                                           });
    const int64_t k_FmtVersion = k_HasRegistry ? k_LockRegistryFormatVersion : k_LockFormatVersion;
    toml::array nodes;
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        toml::table dependencies;
        for (const auto& [k_Alias, k_Target] : k_Package.m_Dependencies)
        {
            dependencies.insert(k_Alias, k_Target);
        }
        toml::table row{{"id", k_Id},
                        {"name", k_Package.m_Name},
                        {"version", k_Package.m_Version},
                        {"declaration", k_Package.m_Declaration},
                        {"dependencies", std::move(dependencies)}};
        if (!k_Package.m_Registry.empty())
        {
            row.insert("source", "registry");
            row.insert("registry", k_Package.m_Registry);
            row.insert("archive_sha256", k_Package.m_ArchiveSha256);
            row.insert("checksum", k_Package.m_Checksum);
        }
        else if (k_Package.m_Git.empty())
        {
            row.insert("source", "path");
            row.insert("path", PortablePath(k_Package.m_LogicalRoot, graph.m_LogicalRoot));
        }
        else
        {
            // RF2.c PK.1 & G0.1: the checksum pins the checkout's content
            // (git_source.hpp).
            row.insert("source", "git");
            row.insert("git", k_Package.m_Git);
            row.insert("rev", k_Package.m_Rev);
            row.insert("checksum", k_Package.m_Checksum);
            if (!k_Package.m_Subdir.empty())
            {
                row.insert("subdir", k_Package.m_Subdir);
            }
            if (k_Package.m_GitTags.size() == 1)
            {
                row.insert("tag", k_Package.m_GitTags.front());
            }
            else if (k_Package.m_GitTags.size() > 1)
            {
                toml::array tags;
                for (const auto& t : k_Package.m_GitTags)
                {
                    tags.push_back(t);
                }
                row.insert("tags", std::move(tags));
            }
            if (k_Package.m_GitBranches.size() == 1)
            {
                row.insert("branch", k_Package.m_GitBranches.front());
            }
            else if (k_Package.m_GitBranches.size() > 1)
            {
                toml::array branches;
                for (const auto& b : k_Package.m_GitBranches)
                {
                    branches.push_back(b);
                }
                row.insert("branches", std::move(branches));
            }
        }
        if (const auto k_Found = features.find(k_Id); k_Found != features.end())
        {
            toml::array names;
            for (const auto& name : k_Found->second)
            {
                names.push_back(name);
            }
            row.insert("features", std::move(names));
        }
        nodes.push_back(std::move(row));
    }
    if (!graph.m_Members.empty())
    {
        // D-B20: a workspace lock names every member instead of one root.
        toml::array members;
        for (const auto& id : graph.m_Members)
        {
            members.push_back(id);
        }
        return toml::table{
            {"format_version", k_FmtVersion}, {"members", std::move(members)}, {"packages", std::move(nodes)}};
    }
    return toml::table{{"format_version", k_FmtVersion}, {"root", graph.m_Entry}, {"packages", std::move(nodes)}};
}

// The `id` of each `[[packages]]` row of a lock (untrusted: non-strings
// skipped; the lock is bounded by MetadataSizeLimit()).
auto LockPackageIds(const toml::table& data) -> std::set<std::string>
{
    std::set<std::string> ids;
    if (const auto* nodes = data["packages"].as_array())
    {
        for (const auto& node : *nodes)
        {
            const auto* row = node.as_table();
            const auto* id = row ? row->get("id") : nullptr;
            if (id && id->as_string())
            {
                ids.insert(id->as_string()->get());
            }
        }
    }
    return ids;
}

// D791: a rewritten lock keeps the build-recorded `[[c_import]]` rows of the
// old one (checked again when the next build reads them).
auto WithCImportRows(toml::table fresh, const toml::table& old) -> toml::table
{
    if (const auto* rows = old.get("c_import"))
    {
        fresh.insert("c_import", *rows);
    }
    if (const auto* rows = old.get("c_source"))
    {
        fresh.insert("c_source", *rows);
    }
    if (const auto* rows = old.get("link_library"))
    {
        // CI.2 D-CI2-7: a row belongs to one package; a package the new lock no
        // longer holds (a removed member or dependency, a new version) takes its
        // rows along. Malformed rows are carried unchanged so the build's reader
        // still reports them.
        const auto* list = rows->as_array();
        const bool k_Tables = list && std::all_of(list->begin(), list->end(),
                                                  [](const auto& node)
                                                  {
                                                      return node.is_table();
                                                  });
        if (!k_Tables)
        {
            fresh.insert("link_library", *rows);
        }
        else
        {
            const auto k_Ids = LockPackageIds(fresh);
            toml::array kept;
            for (const auto& node : *list)
            {
                const auto& row = *node.as_table();
                const auto* package = row.get("package");
                if (!package || !package->as_string() || k_Ids.contains(package->as_string()->get()))
                {
                    kept.push_back(row);
                }
            }
            if (!kept.empty())
            {
                fresh.insert("link_library", std::move(kept));
            }
        }
    }
    return fresh;
}

} // namespace Agni::Project::Internal
