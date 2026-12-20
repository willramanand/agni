#ifndef AGNI_SRC_PACKAGE_PATHS_H_
#define AGNI_SRC_PACKAGE_PATHS_H_

#include <filesystem>
#include <optional>
#include <set>
#include <string>

namespace crux::project::internal {

std::optional<std::filesystem::path> ManifestIn(
    const std::filesystem::path& directory);

bool HasManifest(const std::filesystem::path& directory);

std::filesystem::path RequiredManifestIn(
    const std::filesystem::path& directory);

std::string PortablePath(const std::filesystem::path& path,
                         const std::filesystem::path& root);

std::filesystem::path NormalizeLogical(const std::filesystem::path& p);

std::filesystem::path ContainedPath(const std::filesystem::path& root,
                                    const std::string& relative);

const std::set<std::string>& UnownedDirectories();

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_PATHS_H_
