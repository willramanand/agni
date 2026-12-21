#pragma once

#include <expected>
#include <filesystem>
#include <string>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

[[nodiscard]]
auto ResolveRelativeManifestPath(const std::filesystem::path& root, const std::string& relative,
                                 const std::string& where, bool requireExists, bool directory,
                                 const std::string& absHint = {}) -> std::expected<std::filesystem::path, Error>;

[[nodiscard]]
auto ResolveEnvManifestPath(const std::string& text, const std::string& where, std::filesystem::path& baseOut,
                            bool requireExists) -> std::expected<std::filesystem::path, Error>;

[[nodiscard]]
auto ParseBuildTable(const toml::table& data, const std::filesystem::path& canonicalRoot, Package& package)
    -> std::expected<void, Error>;

} // namespace Agni::Project::Internal
