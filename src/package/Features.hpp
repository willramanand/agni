#pragma once

#include <expected>
#include <map>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::Project
{

// H5.3a slice 2: the root's feature choice (CLI); dependents' requests come
// from manifests.
struct FeatureRequest
{
    std::vector<std::string> m_Features = {};
    bool m_Defaults = true, m_All = false;
};
// Package id -> its sorted enabled features (packages with none are absent):
// per package the union of every dependent's request and (root) `root`, closed
// over `[features]` entries
// (`dep/feature` included). An undeclared name -> PKG0001.
using FeatureSets = std::map<std::string, std::vector<std::string>>;
[[nodiscard]]
auto TryResolveFeatures(const Graph& graph, const FeatureRequest& root) -> std::expected<FeatureSets, Error>;
// Source plan schema 2: per package `features` (from `features`) +
// `declared_features`, and `profiles` (the active chain, e.g. bench > release)
// when not empty. The one-argument form uses the default resolution and no
// profile chain (LSP identity, `agni doc`).
[[nodiscard]]
auto TryRenderSourcePlan(const Graph& graph, const FeatureSets& features, const std::vector<std::string>& profiles)
    -> std::expected<std::string, Error>;
[[nodiscard]]
auto TryRenderSourcePlan(const Graph& graph) -> std::expected<std::string, Error>;
auto RenderGraphJson(const Graph& graph) -> std::string;

} // namespace Agni::Project
