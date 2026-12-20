#ifndef AGNI_SRC_PACKAGE_C_SOURCE_TABLE_H_
#define AGNI_SRC_PACKAGE_C_SOURCE_TABLE_H_

#include <expected>
#include <map>
#include <string>

#include "package/c_inputs.h"
#include "package/error.h"
#include "toml_include.hpp"

namespace crux::project::internal {

[[nodiscard]] std::expected<std::map<std::string, CSource>, Error>
CSourcesFromToml(const toml::node& node);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_C_SOURCE_TABLE_H_
