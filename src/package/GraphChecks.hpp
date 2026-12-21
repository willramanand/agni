#pragma once

#include <expected>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {

[[nodiscard]] std::expected<void, Error> ValidateCycle(const Graph& graph);

[[nodiscard]] std::expected<std::vector<std::string>, Error> ReadLockGitRefs(
    const toml::table& row, const char* single_key, const char* multi_key,
    const char* fail_message);

void PopulateGitPackageSelectors(Graph& graph);

}  // namespace Agni::project::internal
