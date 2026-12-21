#pragma once

#include <cstddef>
#include <expected>
#include <string>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::Cli
{
struct ProjectBuild;
struct ProjectReport;

[[nodiscard]]
auto RunUnitTests(ProjectReport& report, const ProjectBuild& build, const Project::FeatureSets& features,
                  const std::string& filter, std::size_t testWorkers) -> std::expected<int, Project::Error>;
} // namespace Agni::Cli
