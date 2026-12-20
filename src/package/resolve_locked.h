#ifndef AGNI_SRC_PACKAGE_RESOLVE_LOCKED_H_
#define AGNI_SRC_PACKAGE_RESOLVE_LOCKED_H_

#include <expected>
#include <filesystem>
#include <optional>
#include <vector>

#include "git_source.hpp"
#include "package/error.h"
#include "package/package_graph.h"
#include "toml_include.hpp"

namespace Agni::project::internal {

[[nodiscard]] std::expected<std::optional<Graph>, Error> ReadLockedGraph(
    GitFetch git_fetch, const std::filesystem::path& root,
    const toml::table& data,
    const std::vector<std::filesystem::path>& members = {},
    const std::filesystem::path& logical_root = {}, bool locked = false,
    bool offline = false);

}  // namespace Agni::project::internal

#endif  // AGNI_SRC_PACKAGE_RESOLVE_LOCKED_H_
