#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::Project
{

// The package's modules: `.agni` files under its source root, not those of
// nested packages, and not tests/ or examples/ when the source root is the
// package root.
[[nodiscard]]
auto TryModuleSources(const Package& package) -> std::expected<std::vector<std::filesystem::path>, Error>;
struct SourceWalkError
{
    bool m_IsProjectError = false;
    std::string m_Message;
};
auto TryDiscoverPackageSources(const std::filesystem::path& start)
    -> std::expected<std::vector<std::filesystem::path>, SourceWalkError>;
auto TryDirectorySources(const std::filesystem::path& directory)
    -> std::expected<std::vector<std::filesystem::path>, std::string>;

} // namespace Agni::Project
