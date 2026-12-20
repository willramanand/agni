#ifndef AGNI_SRC_PACKAGE_PINS_H_
#define AGNI_SRC_PACKAGE_PINS_H_

#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "toml_include.hpp"

namespace Agni::project::internal {

struct GitKeepPin {
  std::string rev;
  std::string name;
  std::vector<std::string> tags;
  std::vector<std::string> branches;
};

struct RegistryKeepPin {
  std::string version;
  std::string archive_sha256;
  std::string checksum;
};

std::map<std::pair<std::string, std::string>, GitKeepPin> ExtractLockPins(
    const toml::table& lock_data, const std::filesystem::path& scope_root,
    const std::filesystem::path& scope_logical_root,
    const std::filesystem::path& root, const std::string& exclude_alias = {},
    std::string* excluded_rev_out = nullptr,
    std::map<std::pair<std::string, std::string>, RegistryKeepPin>*
        reg_pins_out = nullptr);

}  // namespace Agni::project::internal

#endif  // AGNI_SRC_PACKAGE_PINS_H_
