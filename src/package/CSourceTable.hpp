#pragma once

#include <expected>
#include <map>
#include <string>

#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {

[[nodiscard]] std::expected<std::map<std::string, CSource>, Error>
CSourcesFromToml(const toml::node& node);

}  // namespace Agni::project::internal
