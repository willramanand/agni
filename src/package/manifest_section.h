#ifndef AGNI_SRC_PACKAGE_MANIFEST_SECTION_H_
#define AGNI_SRC_PACKAGE_MANIFEST_SECTION_H_

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "toml_include.hpp"

namespace crux::project {
struct ProjectInputs;

// Package-owned validators. The integration borrows the table only while
// parsing and stores validated values independently of the manifest.
struct ManifestRules {
  std::string (*required)(const toml::table&, const std::string&);
  std::filesystem::path (*contained)(const std::filesystem::path&,
                                     const std::string&);
  bool (*identifier)(std::string_view);
};

struct ManifestSection {
  std::string_view name;
  std::shared_ptr<const ProjectInputs> (*parse)(const toml::table&,
                                                const std::filesystem::path&,
                                                const ManifestRules&);
};

// One closed built-in section, supplied at link time by the application.
extern const ManifestSection kProjectSection;
std::shared_ptr<const ProjectInputs> ReadProjectInputs(
    const toml::table& data, const std::filesystem::path& root,
    const std::filesystem::path& workspace, const ManifestRules& rules);
}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_MANIFEST_SECTION_H_
