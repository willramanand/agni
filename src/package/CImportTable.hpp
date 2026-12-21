#pragma once

#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

auto CImportIdentifier(std::string_view text) -> bool;

auto CImportSegments(std::string_view path) -> std::vector<std::string>;

[[nodiscard]]
auto CImports(const toml::node& node, const std::filesystem::path& root)
    -> std::expected<std::map<std::string, CImport>, Error>;

} // namespace Agni::Project::Internal
