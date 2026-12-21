#pragma once

#include <expected>
#include <string>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::cli {
struct ProjectBuild;
struct ProjectReport;

[[nodiscard]] std::expected<int, Project::Error> RunBenchmarks(
    ProjectReport& report, const ProjectBuild& build,
    const Project::FeatureSets& features, const std::string& filter);
}  // namespace Agni::cli
