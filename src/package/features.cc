#include "project.hpp"
#include "protocol/json_string.h"
#include "toml_include.hpp"
#include <tuple>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "package/diagnostic.h"
#include "package/document.h"
#include "package/paths.h"
#include "platform/input_limits.h"

namespace crux::project {

FeatureSets ResolveFeatures(const Graph& graph, const FeatureRequest& root) {
    // H5.3a slice 2 (spec 16 rule 4): per package the union of what every dependent asks for
    // (its requirement's `features`, plus `default` unless that requirement sets
    // `default_features = false`) and the root request, closed over `[features]` entries
    // (`dep/feature` enables a feature of that dependency). Sets keep cyclic tables finite;
    // each (package, feature) is visited once, so the walk is O(feature edges).
    std::map<std::string, std::set<std::string>> enabled;
    std::set<std::string> defaults;
    std::vector<std::pair<std::string, std::string>> work;
    const auto enable = [&](const std::string& id, const std::string& name, const char* asked) {
        const auto& package = graph.packages.at(id);
        if (!package.features.contains(name)) {
            std::string message = asked;
            message += " feature '";
            message += name; // spelling checked at parse (valid_build_name)
            message += "' that package ";
            message += package.name;
            message += " does not declare in [features]";
            internal::FailPackage("PKG0001", message);
        }
        if (enabled[id].insert(name).second) {
            work.emplace_back(id, name);
        }
    };
    const auto request_defaults = [&](const std::string& id) {
        if (defaults.insert(id).second) {
            for (const auto& name : graph.packages.at(id).default_features) {
                work.emplace_back(id, "\x01" + name); // resolved below like an entry
            }
        }
    };
    const auto& entry = graph.packages.at(graph.entry);
    for (const auto& name : root.features) {
        enable(graph.entry, name, "--features names a");
    }
    if (root.all) {
        for (const auto& [name, unused] : entry.features) {
            enable(graph.entry, name, "--all-features names a");
        }
    }
    if (root.defaults) {
        request_defaults(graph.entry);
    }
    for (const auto& [id, package] : graph.packages) {
        for (const auto& [alias, requirement] : package.requirements) {
            const auto target = package.dependencies.find(alias);
            if (target == package.dependencies.end()) {
                continue;
            }
            for (const auto& name : requirement.features) {
                enable(target->second, name, "a [dependencies] entry requests a");
            }
            if (requirement.default_features) {
                request_defaults(target->second);
            }
        }
    }
    // An entry of a feature (or of `default`, marked \x01) of package `id`: a local feature or
    // `dep/feature` through the package's dependency key.
    const auto entry_of = [&](const std::string& id, const std::string& text) {
        const auto& package = graph.packages.at(id);
        if (const auto slash = text.find('/'); slash != std::string::npos) {
            const auto dependency = package.dependencies.at(text.substr(0, slash));
            enable(dependency, text.substr(slash + 1), "a [features] entry names a");
        } else {
            enable(id, text, "a [features] entry names a");
        }
    };
    while (!work.empty()) {
        auto [id, name] = std::move(work.back());
        work.pop_back();
        if (name.starts_with('\x01')) {
            entry_of(id, name.substr(1));
            continue;
        }
        for (const auto& text : graph.packages.at(id).features.at(name)) {
            entry_of(id, text);
        }
    }
    FeatureSets result;
    for (const auto& [id, names] : enabled) {
        result[id].assign(names.begin(), names.end());
    }
    return result;
}


std::string RenderSourcePlan(const Graph& graph) {
    return RenderSourcePlan(graph, ResolveFeatures(graph, {}), {});
}


std::string RenderSourcePlan(const Graph& graph, const FeatureSets& features,
                        const std::vector<std::string>& profiles) {
    toml::array nodes;
    for (const auto& [id, package] : graph.packages) {
        toml::table dependencies;
        for (const auto& [alias, target] : package.dependencies) {
            dependencies.insert(alias, target);
        }
        // H5.3a slice 2: each package's conditions see its own feature set (Agni E0804 checks
        // names against `declared_features`).
        toml::array declared, enabled;
        for (const auto& [name, unused] : package.features) {
            declared.push_back(name);
        }
        if (const auto found = features.find(id); found != features.end()) {
            for (const auto& name : found->second) {
                enabled.push_back(name);
            }
        }
        nodes.push_back(toml::table{{"id", id},
                                    {"name", package.name},
                                    {"version", package.version},
                                    {"root", package.root.generic_string()},
                                    {"source_root", internal::PortablePath(package.source_root, package.root)},
                                    {"entry", internal::PortablePath(package.entry, package.root)},
                                    {"dependencies", std::move(dependencies)},
                                    {"declared_features", std::move(declared)},
                                    {"features", std::move(enabled)}});
    }
    toml::table data{
        {"schema_version", 2}, {"entry_package", graph.entry}, {"packages", std::move(nodes)}};
    if (!profiles.empty()) {
        toml::array chain;
        for (const auto& name : profiles) {
            chain.push_back(name);
        }
        data.insert("profiles", std::move(chain));
    }
    auto plan = internal::FormatDocument(data);
    // Agni reads the plan under the same bound: refuse here rather than hand it an unreadable one.
    if (plan.size() > MetadataSizeLimit()) {
        internal::FailPackage("PKG0001", "compiler source plan (" + std::to_string(plan.size()) +
                            " bytes) exceeds " + MetadataSizeLimitText());
    }
    return plan;
}


std::string RenderGraphJson(const Graph& graph) {
    std::string result = "[";
    for (const auto& [id, package] : graph.packages) {
        if (result.size() > 1) {
            result += ',';
        }
        const std::string pkg_path = !package.logical_root.empty() && !graph.logical_root.empty()
                                         ? internal::PortablePath(package.logical_root, graph.logical_root)
                                         : internal::PortablePath(package.root, graph.root);
        result += "{\"id\":" + json_string(id) + ",\"name\":" + json_string(package.name) +
                  ",\"version\":" + json_string(package.version) +
                  ",\"source\":\"path\",\"path\":" + json_string(pkg_path) + '}';
    }
    return result + ']';
}


} // namespace crux::project
