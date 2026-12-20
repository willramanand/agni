#ifndef AGNI_SRC_PACKAGE_DISCOVERY_H_
#define AGNI_SRC_PACKAGE_DISCOVERY_H_

#include <filesystem>
#include <optional>
#include <string>

namespace crux::project {

bool ValidAlias(const std::string& text);
std::optional<std::filesystem::path> FindManifestFile(
    const std::filesystem::path& directory);
std::filesystem::path LockPath(const std::filesystem::path& scope_root);
std::filesystem::path Discover(const std::filesystem::path& start,
                               std::filesystem::path* logical_out = nullptr);

// Read the validated package name without resolving dependencies or updating
// the lock.
std::string ManifestPackageName(const std::filesystem::path& root);
// D-B20: `root` (canonical, from discover) is a workspace root without its own
// [package].
bool VirtualWorkspaceRoot(const std::filesystem::path& root);
// Reads and validates `[build] dir` from `root / "agni.toml"` (if present) for
// `agni clean`.
std::optional<std::filesystem::path> ConfiguredBuildDir(
    const std::filesystem::path& root);

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_DISCOVERY_H_
