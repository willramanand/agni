#ifndef AGNI_SRC_PACKAGE_RESOLVE_FRESH_H_
#define AGNI_SRC_PACKAGE_RESOLVE_FRESH_H_

#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "git_source.hpp"
#include "package/error.h"
#include "package/package_graph.h"
#include "package/pins.h"
#include "toml_include.hpp"

namespace crux::project::internal {

[[nodiscard]] std::expected<Graph, Error> ResolveFreshGraph(
    GitFetch git_fetch, const std::filesystem::path& root,
    const toml::table* replacement = nullptr,
    const std::vector<std::filesystem::path>& entries = {},
    const std::filesystem::path& replaced = {},
    const std::filesystem::path& logical_root = {},
    const std::vector<std::filesystem::path>& logical_entries = {},
    const std::map<std::pair<std::string, std::string>, GitKeepPin>* kept_pins =
        nullptr,
    const std::map<std::pair<std::string, std::string>, RegistryKeepPin>*
        kept_reg_pins = nullptr);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_RESOLVE_FRESH_H_
