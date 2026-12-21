#pragma once

#include <optional>
#include <string_view>

namespace Agni {
// Only explicit human help requests are consumed. Leave machine and
// tool-specific protocols, including detailed formatter and binding help, to
// their owners.
std::optional<int> TryCliHelp(int argc, char** argv);
void PrintCliHelp(std::string_view color_flag = {});
}  // namespace Agni
