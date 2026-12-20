#ifndef AGNI_SRC_PACKAGE_RESOLVE_LOCKED_H_
#define AGNI_SRC_PACKAGE_RESOLVE_LOCKED_H_

#include <optional>
#include <vector>

#include "git_source.hpp"
#include "project.hpp"
#include "toml_include.hpp"

namespace crux::project::internal {

std::optional<Graph> ReadLockedGraph(GitFetch git_fetch, const fs::path& root,
                                     const toml::table& data,
                                     const std::vector<fs::path>& members = {},
                                     const fs::path& logical_root = {},
                                     bool locked = false, bool offline = false);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_RESOLVE_LOCKED_H_
