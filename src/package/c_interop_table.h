#ifndef AGNI_SRC_PACKAGE_C_INTEROP_TABLE_H_
#define AGNI_SRC_PACKAGE_C_INTEROP_TABLE_H_

#include "package/c_inputs.h"
#include "toml_include.hpp"

namespace crux::project::internal {

CInteropSpec CInteropFromToml(const toml::node& node, bool is_root);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_C_INTEROP_TABLE_H_
