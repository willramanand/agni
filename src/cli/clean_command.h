#ifndef AGNI_SRC_CLI_CLEAN_COMMAND_H_
#define AGNI_SRC_CLI_CLEAN_COMMAND_H_

#include <filesystem>
#include <string>

namespace crux::cli {
struct ProjectReport;
int RunCleanCommand(const std::filesystem::path& manifest,
                    const std::string& cli_build_dir,
                    const ProjectReport& report);
}  // namespace crux::cli

#endif  // AGNI_SRC_CLI_CLEAN_COMMAND_H_
