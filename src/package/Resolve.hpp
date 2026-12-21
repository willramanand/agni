#pragma once

#include <expected>
#include <filesystem>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::project {

// `offline` (RF2.c PK.1): a git dependency missing from the cache is an error,
// never fetched.
[[nodiscard]] std::expected<Graph, Error> TryResolve(
    const std::filesystem::path& root, bool locked, bool prepare,
    bool offline = false, const std::filesystem::path& logical_root = {});

[[nodiscard]] std::expected<void, Error> TryCreateProject(
    const std::filesystem::path& destination, bool library);

}  // namespace Agni::project
