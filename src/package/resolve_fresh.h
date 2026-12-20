#ifndef AGNI_SRC_PACKAGE_RESOLVE_FRESH_H_
#define AGNI_SRC_PACKAGE_RESOLVE_FRESH_H_

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "git_source.hpp"
#include "package/pins.h"
#include "project.hpp"
#include "toml_include.hpp"

namespace crux::project::internal {

Graph ResolveFreshGraph(
    GitFetch git_fetch, const fs::path& root,
    const toml::table* replacement = nullptr,
    const std::vector<fs::path>& entries = {}, const fs::path& replaced = {},
    const fs::path& logical_root = {},
    const std::vector<fs::path>& logical_entries = {},
    const std::map<std::pair<std::string, std::string>, GitKeepPin>* kept_pins =
        nullptr,
    const std::map<std::pair<std::string, std::string>, RegistryKeepPin>*
        kept_reg_pins = nullptr);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_RESOLVE_FRESH_H_
