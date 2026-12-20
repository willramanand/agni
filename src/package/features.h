#ifndef AGNI_SRC_PACKAGE_FEATURES_H_
#define AGNI_SRC_PACKAGE_FEATURES_H_

#include <expected>
#include <map>
#include <string>
#include <vector>

#include "package/error.h"
#include "package/package_graph.h"

namespace crux::project {

// H5.3a slice 2: the root's feature choice (CLI); dependents' requests come
// from manifests.
struct FeatureRequest {
  std::vector<std::string> features = {};
  bool defaults = true, all = false;
};
// Package id -> its sorted enabled features (packages with none are absent):
// per package the union of every dependent's request and (root) `root`, closed
// over `[features]` entries
// (`dep/feature` included). An undeclared name -> PKG0001.
using FeatureSets = std::map<std::string, std::vector<std::string>>;
[[nodiscard]] std::expected<FeatureSets, Error> TryResolveFeatures(
    const Graph& graph, const FeatureRequest& root);
FeatureSets ResolveFeatures(const Graph& graph, const FeatureRequest& root);
// Source plan schema 2: per package `features` (from `features`) +
// `declared_features`, and `profiles` (the active chain, e.g. bench > release)
// when not empty. The one-argument form uses the default resolution and no
// profile chain (LSP identity, `agni doc`).
[[nodiscard]] std::expected<std::string, Error> TryRenderSourcePlan(
    const Graph& graph, const FeatureSets& features,
    const std::vector<std::string>& profiles);
[[nodiscard]] std::expected<std::string, Error> TryRenderSourcePlan(
    const Graph& graph);
std::string RenderSourcePlan(const Graph& graph, const FeatureSets& features,
                             const std::vector<std::string>& profiles);
std::string RenderSourcePlan(const Graph& graph);
std::string RenderGraphJson(const Graph& graph);

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_FEATURES_H_
