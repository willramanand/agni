#pragma once

#include <expected>
#include <string>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::cli {
struct ProjectReport;
struct ProjectBuild;

[[nodiscard]] std::expected<int, Project::Error> RunTestCommand(
    ProjectReport& report, const ProjectBuild& project_build,
    const Project::FeatureSets& feature_sets, const std::string& test_filter);
}  // namespace Agni::cli
