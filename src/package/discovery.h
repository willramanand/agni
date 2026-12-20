#ifndef AGNI_SRC_PACKAGE_DISCOVERY_H_
#define AGNI_SRC_PACKAGE_DISCOVERY_H_

#include <expected>
#include <filesystem>
#include <optional>
#include <string>

#include "package/error.h"

namespace crux::project {

bool ValidAlias(const std::string& text);
std::optional<std::filesystem::path> FindManifestFile(
    const std::filesystem::path& directory);
std::filesystem::path LockPath(const std::filesystem::path& scope_root);
[[nodiscard]] std::expected<std::filesystem::path, Error> TryDiscover(
    const std::filesystem::path& start,
    std::filesystem::path* logical_out = nullptr);
std::filesystem::path Discover(const std::filesystem::path& start,
                               std::filesystem::path* logical_out = nullptr);

// Read the validated package name without resolving dependencies or updating
// the lock.
[[nodiscard]] std::expected<std::string, Error> TryManifestPackageName(
    const std::filesystem::path& root);
std::string ManifestPackageName(const std::filesystem::path& root);
// D-B20: `root` (canonical, from discover) is a workspace root without its own
// [package].
[[nodiscard]] std::expected<bool, Error> TryVirtualWorkspaceRoot(
    const std::filesystem::path& root);
bool VirtualWorkspaceRoot(const std::filesystem::path& root);
// Reads and validates `[build] dir` from `root / "agni.toml"` (if present) for
// `agni clean`.
[[nodiscard]] std::expected<std::optional<std::filesystem::path>, Error>
TryConfiguredBuildDir(const std::filesystem::path& root);
std::optional<std::filesystem::path> ConfiguredBuildDir(
    const std::filesystem::path& root);

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_DISCOVERY_H_
