#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <vector>

#include "git_source.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

[[nodiscard]]
auto ReadLockedGraph(GitFetch gitFetch, const std::filesystem::path& root, const toml::table& data,
                     const std::vector<std::filesystem::path>& members = {},
                     const std::filesystem::path& logicalRoot = {}, bool locked = false, bool offline = false)
    -> std::expected<std::optional<Graph>, Error>;

} // namespace Agni::Project::Internal
