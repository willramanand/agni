#include "lowering/SourcePaths.hpp"
#include <cctype>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace crux
{
auto RemapSourcePath(const std::string& path, const std::vector<std::pair<std::string, std::string>>& remap)
    -> std::string
{
    // GCC / Clang semantics (D294): the last matching flag wins; a prefix matches on a path
    // component boundary only. Windows paths: `/` == `\`, ASCII case-insensitive.
#ifdef _WIN32
    constexpr bool k_Windows = true;
#else
    constexpr bool k_Windows = false;
#endif
    const auto k_Separator = [](char c)
    {
        return c == '/' || (k_Windows && c == '\\');
    };
    const auto k_Same = [&](char a, char b)
    {
        if (k_Separator(a) && k_Separator(b))
        {
            return true;
        }
        const auto k_UnsignedA = static_cast<unsigned char>(a), k_UnsignedB = static_cast<unsigned char>(b);
        if (k_Windows && k_UnsignedA < 0x80 && k_UnsignedB < 0x80)
        {
            return std::tolower(k_UnsignedA) == std::tolower(k_UnsignedB);
        }
        return a == b;
    };
    for (auto entry = remap.rbegin(); entry != remap.rend(); ++entry)
    {
        const auto& [from, to] = *entry;
        if (from.empty() || from.size() > path.size())
        {
            continue;
        }
        bool match = true;
        for (size_t i = 0; i < from.size() && match; ++i)
        {
            match = k_Same(path[i], from[i]);
        }
        if (match && (path.size() == from.size() || k_Separator(from.back()) || k_Separator(path[from.size()])))
        {
            return to + path.substr(from.size());
        }
    }
    return path;
}
} // namespace crux
