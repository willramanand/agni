#pragma once

#include <expected>

#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project::Internal
{

[[nodiscard]]
auto CInteropFromToml(const toml::node& node, bool isRoot) -> std::expected<CInteropSpec, Error>;

} // namespace Agni::Project::Internal
