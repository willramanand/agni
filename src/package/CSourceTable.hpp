#pragma once

#include <expected>
#include <map>
#include <string>

#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

[[nodiscard]]
auto CSourcesFromToml(const toml::node& node) -> std::expected<std::map<std::string, CSource>, Error>;

} // namespace Agni::Project::Internal
