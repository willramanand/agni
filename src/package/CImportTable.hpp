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

namespace Agni::project::internal {

bool CImportIdentifier(std::string_view text);

std::vector<std::string> CImportSegments(std::string_view path);

[[nodiscard]] std::expected<std::map<std::string, CImport>, Error> CImports(
    const toml::node& node, const std::filesystem::path& root);

}  // namespace Agni::project::internal
