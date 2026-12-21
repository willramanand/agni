#pragma once

#include <expected>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::cli {
struct ProjectBuild;
struct ProjectReport;

// Call after successful compilation or documentation generation. Returns
// true only when it emitted a failure report.
[[nodiscard]] std::expected<bool, Project::Error> EmitConventionViolations(
    const ProjectBuild& build, const Project::FeatureSets& feature_sets,
    ProjectReport& report);

[[nodiscard]] std::expected<int, Project::Error> RunDocCommand(
    const ProjectBuild& build, const Project::FeatureSets& feature_sets,
    ProjectReport& report);
}  // namespace Agni::cli
