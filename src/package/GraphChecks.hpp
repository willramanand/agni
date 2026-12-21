#pragma once

#include <expected>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

[[nodiscard]]
auto ValidateCycle(const Graph& graph) -> std::expected<void, Error>;

[[nodiscard]]
auto ReadLockGitRefs(const toml::table& row, const char* singleKey, const char* multiKey, const char* failMessage)
    -> std::expected<std::vector<std::string>, Error>;

void PopulateGitPackageSelectors(Graph& graph);

} // namespace Agni::Project::Internal
