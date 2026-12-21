#pragma once

#include <expected>
#include <string>
#include <string_view>

#include "package/Error.hpp"

namespace Agni::Project::Internal
{

[[nodiscard]]
auto PackageError(const std::string& code, const std::string& message) -> std::unexpected<Error>;

auto ShownKey(std::string_view key) -> std::string;

[[nodiscard]]
auto RequireDependencyAlias(const std::string& alias) -> std::expected<void, Error>;

auto ValidLibraryDir(std::string_view text) -> bool;

} // namespace Agni::Project::Internal
