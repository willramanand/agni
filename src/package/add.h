#ifndef AGNI_SRC_PACKAGE_ADD_H_
#define AGNI_SRC_PACKAGE_ADD_H_

#include <expected>
#include <filesystem>
#include <string>

#include "package/error.h"
#include "package/package_graph.h"

namespace crux::project {

// `agni add ALIAS --path DIR` or `--git URL [--rev H | --tag T | --branch B |
// --version V]
// [--subdir D | --package P]`.
struct AddSource {
  std::filesystem::path path;
  std::string git, rev, tag, branch, version, subdir, package;
  std::string registry;
  bool is_registry = false;
};
// Writes the requirement into the manifest and re-resolves the lock (git:
// fetched unless `offline`). The same source again only re-resolves; `locked`
// refuses any change.
[[nodiscard]] std::expected<void, Error> TryAddDependency(
    const std::filesystem::path& root, const std::string& alias,
    const AddSource& source, bool locked, bool offline = false,
    const std::filesystem::path& logical_root = {});
void AddDependency(const std::filesystem::path& root, const std::string& alias,
                   const AddSource& source, bool locked, bool offline = false,
                   const std::filesystem::path& logical_root = {});
// `agni update [ALIAS]` (D-B19): resolves from the manifests alone (the old
// lock's selections are ignored) and rewrites agni.lock. A git package whose
// (url, rev) the old lock already pinned must still have that checksum (else
// PKG0007, nothing written). ALIAS (a dependency of the root package)
// re-fetches that git dependency first unless `offline`.
[[nodiscard]] std::expected<Graph, Error> TryUpdate(
    const std::filesystem::path& root, const std::string& alias, bool offline,
    const std::filesystem::path& logical_root = {});
Graph Update(const std::filesystem::path& root, const std::string& alias,
             bool offline, const std::filesystem::path& logical_root = {});

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_ADD_H_
