#ifndef AGNI_SRC_PACKAGE_C_SOURCE_TABLE_H_
#define AGNI_SRC_PACKAGE_C_SOURCE_TABLE_H_

#include <map>
#include <string>

#include "package/c_inputs.h"
#include "toml_include.hpp"

namespace crux::project::internal {

std::map<std::string, CSource> CSourcesFromToml(const toml::node& node);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_C_SOURCE_TABLE_H_
