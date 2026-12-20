#ifndef AGNI_SRC_PACKAGE_PATHS_H_
#define AGNI_SRC_PACKAGE_PATHS_H_

#include <optional>
#include <set>
#include <string>
#include "project.hpp"

namespace crux::project::internal {

std::optional<fs::path> ManifestIn(const fs::path& directory);


bool HasManifest(const fs::path& directory);


fs::path RequiredManifestIn(const fs::path& directory);


std::string PortablePath(const fs::path& path, const fs::path& root);


fs::path NormalizeLogical(const fs::path& p);


fs::path ContainedPath(const fs::path& root, const std::string& relative);


const std::set<std::string>& UnownedDirectories();


} // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_PATHS_H_
