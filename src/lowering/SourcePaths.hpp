#pragma once

#include <string>
#include <utility>
#include <vector>

namespace crux
{
// `path` with the last `remap` prefix that matches on a component boundary
// replaced (or unchanged). Windows: `/` and `\` equal, ASCII case-insensitive.
[[nodiscard]]
auto RemapSourcePath(const std::string& path, const std::vector<std::pair<std::string, std::string>>& remap)
    -> std::string;
} // namespace crux
