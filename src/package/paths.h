#ifndef AGNI_SRC_PACKAGE_PATHS_H_
#define AGNI_SRC_PACKAGE_PATHS_H_

#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>

#include "package/error.h"

namespace Agni::project::internal {

std::optional<std::filesystem::path> ManifestIn(
    const std::filesystem::path& directory);

[[nodiscard]] std::expected<bool, Error> HasManifest(
    const std::filesystem::path& directory);

std::filesystem::path RequiredManifestIn(
    const std::filesystem::path& directory);

std::string PortablePath(const std::filesystem::path& path,
                         const std::filesystem::path& root);

std::filesystem::path NormalizeLogical(const std::filesystem::path& p);

[[nodiscard]] std::expected<std::filesystem::path, Error> ContainedPath(
    const std::filesystem::path& root, const std::string& relative);

const std::set<std::string>& UnownedDirectories();

}  // namespace Agni::project::internal

#endif  // AGNI_SRC_PACKAGE_PATHS_H_
