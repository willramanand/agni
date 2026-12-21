#pragma once

#include <expected>

#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {

[[nodiscard]] std::expected<CInteropSpec, Error> CInteropFromToml(
    const toml::node& node, bool is_root);

}  // namespace Agni::project::internal
