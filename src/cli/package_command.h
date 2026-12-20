#ifndef AGNI_SRC_CLI_PACKAGE_COMMAND_H_
#define AGNI_SRC_CLI_PACKAGE_COMMAND_H_

#include <expected>

#include "package/error.h"

namespace crux::cli {
struct ProjectOptions;
struct ProjectReport;

// Returns true after emitting the result of a package, registry or upgrade
// command. Other commands continue to project graph planning.
[[nodiscard]] std::expected<bool, project::Error> RunPackageCommand(
    const ProjectOptions& options, ProjectReport& report);
}  // namespace crux::cli

#endif  // AGNI_SRC_CLI_PACKAGE_COMMAND_H_
