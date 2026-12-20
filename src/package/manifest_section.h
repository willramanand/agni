#ifndef AGNI_SRC_PACKAGE_MANIFEST_SECTION_H_
#define AGNI_SRC_PACKAGE_MANIFEST_SECTION_H_

#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "package/error.h"
#include "toml_include.hpp"

namespace Agni::project {
struct ProjectInputs;

// Package-owned validators. The integration borrows the table only while
// parsing and stores validated values independently of the manifest.
struct ManifestRules {
  std::expected<std::string, Error> (*required)(const toml::table&,
                                                const std::string&);
  std::expected<std::filesystem::path, Error> (*contained)(
      const std::filesystem::path&, const std::string&);
  bool (*identifier)(std::string_view);
};

struct ManifestSection {
  std::string_view name;
  std::expected<std::shared_ptr<const ProjectInputs>, Error> (*parse)(
      const toml::table&, const std::filesystem::path&, const ManifestRules&);
};

// One closed built-in section, supplied at link time by the application.
extern const ManifestSection kProjectSection;
std::expected<std::shared_ptr<const ProjectInputs>, Error> ReadProjectInputs(
    const toml::table& data, const std::filesystem::path& root,
    const std::filesystem::path& workspace, const ManifestRules& rules);
}  // namespace Agni::project

#endif  // AGNI_SRC_PACKAGE_MANIFEST_SECTION_H_
