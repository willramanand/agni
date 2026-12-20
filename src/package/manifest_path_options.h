#ifndef AGNI_SRC_PACKAGE_MANIFEST_PATH_OPTIONS_H_
#define AGNI_SRC_PACKAGE_MANIFEST_PATH_OPTIONS_H_

#include <string>

#include "project.hpp"
#include "toml_include.hpp"

namespace crux::project::internal {

fs::path ResolveRelativeManifestPath(const fs::path& root,
                                     const std::string& relative,
                                     const std::string& where,
                                     bool require_exists, bool directory,
                                     const std::string& abs_hint = {});

fs::path ResolveEnvManifestPath(const std::string& text,
                                const std::string& where, fs::path& base_out,
                                bool require_exists);

void ParseBuildTable(const toml::table& data, const fs::path& canonical_root,
                     Package& package);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_MANIFEST_PATH_OPTIONS_H_
