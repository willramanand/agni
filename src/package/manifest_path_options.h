#ifndef AGNI_SRC_PACKAGE_MANIFEST_PATH_OPTIONS_H_
#define AGNI_SRC_PACKAGE_MANIFEST_PATH_OPTIONS_H_

#include <expected>
#include <filesystem>
#include <string>

#include "package/error.h"
#include "package/package_graph.h"
#include "toml_include.hpp"

namespace crux::project::internal {

[[nodiscard]] std::expected<std::filesystem::path, Error>
ResolveRelativeManifestPath(const std::filesystem::path& root,
                            const std::string& relative,
                            const std::string& where, bool require_exists,
                            bool directory, const std::string& abs_hint = {});

[[nodiscard]] std::expected<std::filesystem::path, Error>
ResolveEnvManifestPath(const std::string& text, const std::string& where,
                       std::filesystem::path& base_out, bool require_exists);

[[nodiscard]] std::expected<void, Error> ParseBuildTable(
    const toml::table& data, const std::filesystem::path& canonical_root,
    Package& package);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_MANIFEST_PATH_OPTIONS_H_
