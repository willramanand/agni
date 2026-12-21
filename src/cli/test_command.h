#ifndef AGNI_SRC_CLI_TEST_COMMAND_H_
#define AGNI_SRC_CLI_TEST_COMMAND_H_

#include <expected>
#include <string>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::cli {
struct ProjectReport;
struct ProjectBuild;

[[nodiscard]] std::expected<int, project::Error> RunTestCommand(
    ProjectReport& report, const ProjectBuild& project_build,
    const project::FeatureSets& feature_sets, const std::string& test_filter);
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_TEST_COMMAND_H_
