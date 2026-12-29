#pragma once

#include <expected>

#include "package/Error.hpp"

namespace Agni::Cli
{
struct ProjectOptions;
struct ProjectReport;

// Returns true after emitting the result of a package, registry or upgrade
// command. Other commands continue to project graph planning.
[[nodiscard]]
auto RunPackageCommand(const ProjectOptions& options, ProjectReport& report) -> std::expected<bool, Project::Error>;
} // namespace Agni::Cli
