#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>

#include "package/Error.hpp"

namespace Agni::Project
{

auto ValidAlias(const std::string& text) -> bool;
auto FindManifestFile(const std::filesystem::path& directory) -> std::optional<std::filesystem::path>;
auto LockPath(const std::filesystem::path& scopeRoot) -> std::filesystem::path;
[[nodiscard]]
auto TryDiscover(const std::filesystem::path& start, std::filesystem::path* logicalOut = nullptr)
    -> std::expected<std::filesystem::path, Error>;

// Read the validated package name without resolving dependencies or updating
// the lock.
[[nodiscard]]
auto TryManifestPackageName(const std::filesystem::path& root) -> std::expected<std::string, Error>;
// D-B20: `root` (canonical, from discover) is a workspace root without its own
// [package].
[[nodiscard]]
auto TryVirtualWorkspaceRoot(const std::filesystem::path& root) -> std::expected<bool, Error>;
// Reads and validates `[build] dir` from `root / "agni.toml"` (if present) for
// `agni clean`.
[[nodiscard]]
auto TryConfiguredBuildDir(const std::filesystem::path& root)
    -> std::expected<std::optional<std::filesystem::path>, Error>;

} // namespace Agni::Project
