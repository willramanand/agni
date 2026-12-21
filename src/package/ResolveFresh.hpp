#pragma once

#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "git_source.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "package/Pins.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {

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

}  // namespace Agni::project::internal
