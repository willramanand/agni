#ifndef AGNI_SRC_PACKAGE_RESOLVE_H_
#define AGNI_SRC_PACKAGE_RESOLVE_H_

#include <expected>
#include <filesystem>

#include "package/error.h"
#include "package/package_graph.h"

namespace Agni::project {

// `offline` (RF2.c PK.1): a git dependency missing from the cache is an error,
// never fetched.
[[nodiscard]] std::expected<Graph, Error> TryResolve(
    const std::filesystem::path& root, bool locked, bool prepare,
    bool offline = false, const std::filesystem::path& logical_root = {});

[[nodiscard]] std::expected<void, Error> TryCreateProject(
    const std::filesystem::path& destination, bool library);

}  // namespace Agni::project

#endif  // AGNI_SRC_PACKAGE_RESOLVE_H_
