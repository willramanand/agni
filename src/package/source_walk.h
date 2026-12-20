#ifndef AGNI_SRC_PACKAGE_SOURCE_WALK_H_
#define AGNI_SRC_PACKAGE_SOURCE_WALK_H_

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/package_graph.h"

namespace crux::project {

// agni fmt inputs: the package's .agni sources (source root, tests/, examples/,
// the entry; not nested packages), and every .agni file under a directory.
// Sorted, without links, hidden directories or vendor/third_party/build trees.
std::vector<std::filesystem::path> PackageSources(
    const std::filesystem::path& root);
// The package's modules: `.agni` files under its source root, not those of
// nested packages, and not tests/ or examples/ when the source root is the
// package root.
std::vector<std::filesystem::path> ModuleSources(const Package& package);
std::vector<std::filesystem::path> DirectorySources(
    const std::filesystem::path& directory);
struct SourceWalkError {
  bool is_project_error = false;
  std::string message;
};
std::expected<std::vector<std::filesystem::path>, SourceWalkError>
TryDiscoverPackageSources(const std::filesystem::path& start);
std::expected<std::vector<std::filesystem::path>, std::string>
TryDirectorySources(const std::filesystem::path& directory);

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_SOURCE_WALK_H_
