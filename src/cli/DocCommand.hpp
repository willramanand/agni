#pragma once

#include <expected>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::Cli
{
struct ProjectBuild;
struct ProjectReport;

// Call after successful compilation or documentation generation. Returns
// true only when it emitted a failure report.
[[nodiscard]]
auto EmitConventionViolations(const ProjectBuild& build, const Project::FeatureSets& featureSets,
                              const ProjectReport& report) -> std::expected<bool, Project::Error>;

[[nodiscard]]
auto RunDocCommand(const ProjectBuild& build, const Project::FeatureSets& featureSets, ProjectReport& report)
    -> std::expected<int, Project::Error>;
} // namespace Agni::Cli
