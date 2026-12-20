#ifndef AGNI_SRC_CLI_DOC_COMMAND_H_
#define AGNI_SRC_CLI_DOC_COMMAND_H_

#include "package/features.h"

namespace crux::cli {
struct ProjectBuild;
struct ProjectReport;

// Call after successful compilation or documentation generation. Returns
// true only when it emitted a failure report.
bool EmitConventionViolations(const ProjectBuild& build,
                              const project::FeatureSets& feature_sets,
                              ProjectReport& report);

int RunDocCommand(const ProjectBuild& build,
                  const project::FeatureSets& feature_sets,
                  ProjectReport& report);
}  // namespace crux::cli

#endif  // AGNI_SRC_CLI_DOC_COMMAND_H_
