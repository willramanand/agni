#pragma once

#include <expected>
#include <filesystem>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::Project
{

// `offline` (RF2.c PK.1): a git dependency missing from the cache is an error,
// never fetched.
[[nodiscard]]
auto TryResolve(const std::filesystem::path& root, bool locked, bool prepare, bool offline = false,
                const std::filesystem::path& logicalRoot = {}) -> std::expected<Graph, Error>;

[[nodiscard]]
auto TryCreateProject(const std::filesystem::path& destination, bool library) -> std::expected<void, Error>;

} // namespace Agni::Project
