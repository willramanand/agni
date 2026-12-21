#pragma once

#include <expected>
#include <string>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::Cli
{
struct ProjectReport;
struct ProjectBuild;

[[nodiscard]]
auto RunTestCommand(ProjectReport& report, const ProjectBuild& projectBuild, const Project::FeatureSets& featureSets,
                    const std::string& testFilter) -> std::expected<int, Project::Error>;
} // namespace Agni::Cli
