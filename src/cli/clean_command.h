#ifndef AGNI_SRC_CLI_CLEAN_COMMAND_H_
#define AGNI_SRC_CLI_CLEAN_COMMAND_H_

#include <expected>
#include <filesystem>
#include <string>

#include "package/error.h"

namespace crux::cli {
struct ProjectReport;
[[nodiscard]] std::expected<int, project::Error> RunCleanCommand(
    const std::filesystem::path& manifest, const std::string& cli_build_dir,
    const ProjectReport& report);
}  // namespace crux::cli

#endif  // AGNI_SRC_CLI_CLEAN_COMMAND_H_
