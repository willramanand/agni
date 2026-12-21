#pragma once

#include <cstddef>
#include <expected>
#include <string>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::cli {
struct ProjectBuild;
struct ProjectReport;

[[nodiscard]] std::expected<int, Project::Error> RunUnitTests(
    ProjectReport& report, const ProjectBuild& build,
    const Project::FeatureSets& features, const std::string& filter,
    std::size_t test_workers);
}  // namespace Agni::cli
