#ifndef AGNI_SRC_PACKAGE_C_IMPORT_TABLE_H_
#define AGNI_SRC_PACKAGE_C_IMPORT_TABLE_H_

#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "package/c_inputs.h"
#include "package/error.h"
#include "toml_include.hpp"

namespace crux::project::internal {

bool CImportIdentifier(std::string_view text);

std::vector<std::string> CImportSegments(std::string_view path);

[[nodiscard]] std::expected<std::map<std::string, CImport>, Error> CImports(
    const toml::node& node, const std::filesystem::path& root);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_C_IMPORT_TABLE_H_
