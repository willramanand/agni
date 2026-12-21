#ifndef AGNI_SRC_CLI_UNIT_TEST_RUNNER_H_
#define AGNI_SRC_CLI_UNIT_TEST_RUNNER_H_

#include <cstddef>
#include <expected>
#include <string>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::cli {
struct ProjectBuild;
struct ProjectReport;

[[nodiscard]] std::expected<int, project::Error> RunUnitTests(
    ProjectReport& report, const ProjectBuild& build,
    const project::FeatureSets& features, const std::string& filter,
    std::size_t test_workers);
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_UNIT_TEST_RUNNER_H_
