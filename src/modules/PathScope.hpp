#pragma once

#include <filesystem>

namespace Agni
{

// Component comparison only. The caller chooses lexical or canonical paths.
inline auto WithinRoot(const std::filesystem::path& path, const std::filesystem::path& allowedRoot) -> bool
{
    auto r = allowedRoot.begin();
    auto p = path.begin();
    for (; r != allowedRoot.end(); ++r, ++p)
    {
        if (p == path.end() || *r != *p)
        {
            return false;
        }
    }
    return true;
}

} // namespace Agni
