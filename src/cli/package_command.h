#ifndef AGNI_SRC_CLI_PACKAGE_COMMAND_H_
#define AGNI_SRC_CLI_PACKAGE_COMMAND_H_

#include <expected>

#include "package/Error.hpp"

namespace Agni::cli {
struct ProjectOptions;
struct ProjectReport;

// Returns true after emitting the result of a package, registry or upgrade
// command. Other commands continue to project graph planning.
[[nodiscard]] std::expected<bool, Project::Error> RunPackageCommand(
    const ProjectOptions& options, ProjectReport& report);
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_PACKAGE_COMMAND_H_
