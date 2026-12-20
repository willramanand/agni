#ifndef AGNI_SRC_CLI_CLI_HELP_H_
#define AGNI_SRC_CLI_CLI_HELP_H_

#include <optional>
#include <string_view>

namespace crux {
// Only explicit human help requests are consumed. Leave machine and
// tool-specific protocols, including detailed formatter and binding help, to
// their owners.
std::optional<int> try_cli_help(int argc, char** argv);
void print_cli_help(std::string_view color_flag = {});
}  // namespace crux

#endif  // AGNI_SRC_CLI_CLI_HELP_H_
