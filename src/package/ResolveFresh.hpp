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

namespace Agni::Project::Internal
{

[[nodiscard]]
auto ResolveFreshGraph(GitFetch gitFetch, const std::filesystem::path& root, const toml::table* replacement = nullptr,
                       const std::vector<std::filesystem::path>& entries = {},
                       const std::filesystem::path& replaced = {}, const std::filesystem::path& logicalRoot = {},
                       const std::vector<std::filesystem::path>& logicalEntries = {},
                       const std::map<std::pair<std::string, std::string>, GitKeepPin>* keptPins = nullptr,
                       const std::map<std::pair<std::string, std::string>, RegistryKeepPin>* keptRegPins = nullptr)
    -> std::expected<Graph, Error>;

} // namespace Agni::Project::Internal
