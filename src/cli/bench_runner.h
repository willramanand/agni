#ifndef AGNI_SRC_CLI_BENCH_RUNNER_H_
#define AGNI_SRC_CLI_BENCH_RUNNER_H_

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

#endif  // AGNI_SRC_CLI_BENCH_RUNNER_H_
