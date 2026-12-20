#ifndef AGNI_SRC_PACKAGE_C_INTEROP_TABLE_H_
#define AGNI_SRC_PACKAGE_C_INTEROP_TABLE_H_

#include <expected>

#include "package/c_inputs.h"
#include "package/error.h"
#include "toml_include.hpp"

namespace crux::project::internal {

[[nodiscard]] std::expected<CInteropSpec, Error> CInteropFromToml(
    const toml::node& node, bool is_root);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_C_INTEROP_TABLE_H_
