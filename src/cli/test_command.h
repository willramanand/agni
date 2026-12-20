#ifndef AGNI_SRC_CLI_TEST_COMMAND_H_
#define AGNI_SRC_CLI_TEST_COMMAND_H_

#include <string>

#include "package/features.h"

namespace crux::cli {
struct ProjectReport;
struct ProjectBuild;

int RunTestCommand(ProjectReport& report, const ProjectBuild& project_build,
                   const project::FeatureSets& feature_sets,
                   const std::string& test_filter);
}  // namespace crux::cli

#endif  // AGNI_SRC_CLI_TEST_COMMAND_H_
