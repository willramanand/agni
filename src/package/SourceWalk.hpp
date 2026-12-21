#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::project {

// The package's modules: `.agni` files under its source root, not those of
// nested packages, and not tests/ or examples/ when the source root is the
// package root.
[[nodiscard]] std::expected<std::vector<std::filesystem::path>, Error>
TryModuleSources(const Package& package);
struct SourceWalkError {
  bool is_project_error = false;
  std::string message;
};
std::expected<std::vector<std::filesystem::path>, SourceWalkError>
TryDiscoverPackageSources(const std::filesystem::path& start);
std::expected<std::vector<std::filesystem::path>, std::string>
TryDirectorySources(const std::filesystem::path& directory);

}  // namespace Agni::project
