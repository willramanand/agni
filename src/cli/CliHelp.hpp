#pragma once

#include <optional>
#include <string_view>

namespace Agni
{
// Only explicit human help requests are consumed. Leave machine and
// tool-specific protocols, including detailed formatter and binding help, to
// their owners.
auto TryCliHelp(int argc, const char* const* argv) -> std::optional<int>;
void PrintCliHelp(std::string_view colorFlag = {});
} // namespace Agni
