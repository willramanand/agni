#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>

#include "package/Error.hpp"

namespace Agni::Project::Internal
{

auto ManifestIn(const std::filesystem::path& directory) -> std::optional<std::filesystem::path>;

[[nodiscard]]
auto HasManifest(const std::filesystem::path& directory) -> std::expected<bool, Error>;

auto RequiredManifestIn(const std::filesystem::path& directory) -> std::filesystem::path;

auto PortablePath(const std::filesystem::path& path, const std::filesystem::path& root) -> std::string;

auto NormalizeLogical(const std::filesystem::path& p) -> std::filesystem::path;

[[nodiscard]]
auto ContainedPath(const std::filesystem::path& root, const std::string& relative)
    -> std::expected<std::filesystem::path, Error>;

auto UnownedDirectories() -> const std::set<std::string>&;

} // namespace Agni::Project::Internal
