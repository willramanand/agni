#include "package/Features.hpp"

#include <expected>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "package/Diagnostic.hpp"
#include "package/Document.hpp"
#include "package/PackageGraph.hpp"
#include "package/Paths.hpp"
#include "platform/InputLimits.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project
{

auto TryResolveFeatures(const Graph& graph, const FeatureRequest& root) -> std::expected<FeatureSets, Error>
{
    // H5.3a slice 2 (spec 16 rule 4): per package the union of what every
    // dependent asks for (its requirement's `features`, plus `default` unless
    // that requirement sets `default_features = false`) and the root request,
    // closed over `[features]` entries
    // (`dep/feature` enables a feature of that dependency). Sets keep cyclic
    // tables finite; each (package, feature) is visited once, so the walk is
    // O(feature edges).
    std::map<std::string, std::set<std::string>> enabled;
    std::set<std::string> defaults;
    std::vector<std::pair<std::string, std::string>> work;
    const auto k_Enable = [&](const std::string& id, const std::string& name,
                              const char* asked) -> std::expected<void, Error>
    {
        const auto& package = graph.m_Packages.at(id);
        if (!package.m_Features.contains(name))
        {
            std::string message = asked;
            message += " feature '";
            message += name; // spelling checked at parse (valid_build_name)
            message += "' that package ";
            message += package.m_Name;
            message += " does not declare in [features]";
            return Internal::PackageError("PKG0001", message);
        }
        if (enabled[id].insert(name).second)
        {
            work.emplace_back(id, name);
        }
        return {};
    };
    const auto k_RequestDefaults = [&](const std::string& id)
    {
        if (defaults.insert(id).second)
        {
            for (const auto& name : graph.m_Packages.at(id).m_DefaultFeatures)
            {
                work.emplace_back(id, "\x01" + name); // resolved below like an entry
            }
        }
    };
    const auto& entry = graph.m_Packages.at(graph.m_Entry);
    for (const auto& name : root.m_Features)
    {
        if (auto ok = k_Enable(graph.m_Entry, name, "--features names a"); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    if (root.m_All)
    {
        for (const auto& [k_Name, k_Unused] : entry.m_Features)
        {
            if (auto ok = k_Enable(graph.m_Entry, k_Name, "--all-features names a"); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    if (root.m_Defaults)
    {
        k_RequestDefaults(graph.m_Entry);
    }
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        for (const auto& [k_Alias, k_Requirement] : k_Package.m_Requirements)
        {
            const auto k_Target = k_Package.m_Dependencies.find(k_Alias);
            if (k_Target == k_Package.m_Dependencies.end())
            {
                continue;
            }
            for (const auto& name : k_Requirement.m_Features)
            {
                if (auto ok = k_Enable(k_Target->second, name, "a [dependencies] entry requests a"); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            if (k_Requirement.m_DefaultFeatures)
            {
                k_RequestDefaults(k_Target->second);
            }
        }
    }
    // An entry of a feature (or of `default`, marked \x01) of package `id`: a
    // local feature or `dep/feature` through the package's dependency key.
    const auto k_EntryOf = [&](const std::string& id, const std::string& text) -> std::expected<void, Error>
    {
        const auto& package = graph.m_Packages.at(id);
        if (const auto k_Slash = text.find('/'); k_Slash != std::string::npos)
        {
            const auto k_Dependency = package.m_Dependencies.at(text.substr(0, k_Slash));
            return k_Enable(k_Dependency, text.substr(k_Slash + 1), "a [features] entry names a");
        }
        return k_Enable(id, text, "a [features] entry names a");
    };
    while (!work.empty())
    {
        auto [id, name] = std::move(work.back());
        work.pop_back();
        if (name.starts_with('\x01'))
        {
            if (auto ok = k_EntryOf(id, name.substr(1)); !ok)
            {
                return std::unexpected(ok.error());
            }
            continue;
        }
        for (const auto& text : graph.m_Packages.at(id).m_Features.at(name))
        {
            if (auto ok = k_EntryOf(id, text); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    FeatureSets result;
    for (const auto& [k_Id, k_Names] : enabled)
    {
        result[k_Id].assign(k_Names.begin(), k_Names.end());
    }
    return result;
}

auto TryRenderSourcePlan(const Graph& graph) -> std::expected<std::string, Error>
{
    auto features = TryResolveFeatures(graph, {});
    if (!features)
    {
        return std::unexpected(features.error());
    }
    return TryRenderSourcePlan(graph, *features, {});
}

auto TryRenderSourcePlan(const Graph& graph, const FeatureSets& features, const std::vector<std::string>& profiles)
    -> std::expected<std::string, Error>
{
    toml::array nodes;
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        toml::table dependencies;
        for (const auto& [k_Alias, k_Target] : k_Package.m_Dependencies)
        {
            dependencies.insert(k_Alias, k_Target);
        }
        // H5.3a slice 2: each package's conditions see its own feature set (Agni
        // E0804 checks names against `declared_features`).
        toml::array declared;
        toml::array enabled;
        for (const auto& [k_Name, k_Unused] : k_Package.m_Features)
        {
            declared.push_back(k_Name);
        }
        if (const auto k_Found = features.find(k_Id); k_Found != features.end())
        {
            for (const auto& name : k_Found->second)
            {
                enabled.push_back(name);
            }
        }
        toml::table node{{"id", k_Id},
                         {"name", k_Package.m_Name},
                         {"version", k_Package.m_Version},
                         {"root", k_Package.m_Root.generic_string()},
                         {"source_root", Internal::PortablePath(k_Package.m_SourceRoot, k_Package.m_Root)},
                         {"entry", Internal::PortablePath(k_Package.m_Entry, k_Package.m_Root)},
                         {"dependencies", std::move(dependencies)},
                         {"declared_features", std::move(declared)},
                         {"features", std::move(enabled)}};
        if (k_Package.m_LanguageModeExplicit)
        {
            node.insert("language", std::string(Agni::LanguageModeName(k_Package.m_LanguageMode)));
        }
        nodes.push_back(std::move(node));
    }
    toml::table data{{"schema_version", 2}, {"entry_package", graph.m_Entry}, {"packages", std::move(nodes)}};
    if (!profiles.empty())
    {
        toml::array chain;
        for (const auto& name : profiles)
        {
            chain.push_back(name);
        }
        data.insert("profiles", std::move(chain));
    }
    auto plan = Internal::FormatDocument(data);
    // Agni reads the plan under the same bound: refuse here rather than hand it
    // an unreadable one.
    if (plan.size() > MetadataSizeLimit())
    {
        return Internal::PackageError("PKG0001", "compiler source plan (" + std::to_string(plan.size()) +
                                                     " bytes) exceeds " + MetadataSizeLimitText());
    }
    return plan;
}

auto RenderGraphJson(const Graph& graph) -> std::string
{
    std::string result = "[";
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        if (result.size() > 1)
        {
            result += ',';
        }
        const std::string k_PkgPath = !k_Package.m_LogicalRoot.empty() && !graph.m_LogicalRoot.empty()
                                          ? Internal::PortablePath(k_Package.m_LogicalRoot, graph.m_LogicalRoot)
                                          : Internal::PortablePath(k_Package.m_Root, graph.m_Root);
        result += "{\"id\":" + Agni::Support::JsonString(k_Id) +
                  ",\"name\":" + Agni::Support::JsonString(k_Package.m_Name) +
                  ",\"version\":" + Agni::Support::JsonString(k_Package.m_Version) +
                  ",\"source\":\"path\",\"path\":" + Agni::Support::JsonString(k_PkgPath) + '}';
    }
    return result + ']';
}

} // namespace Agni::Project
