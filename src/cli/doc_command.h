#ifndef AGNI_SRC_CLI_DOC_COMMAND_H_
#define AGNI_SRC_CLI_DOC_COMMAND_H_

#include <expected>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::cli {
struct ProjectBuild;
struct ProjectReport;

// Call after successful compilation or documentation generation. Returns
// true only when it emitted a failure report.
[[nodiscard]] std::expected<bool, project::Error> EmitConventionViolations(
    const ProjectBuild& build, const project::FeatureSets& feature_sets,
    ProjectReport& report);

[[nodiscard]] std::expected<int, project::Error> RunDocCommand(
    const ProjectBuild& build, const project::FeatureSets& feature_sets,
    ProjectReport& report);
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_DOC_COMMAND_H_
