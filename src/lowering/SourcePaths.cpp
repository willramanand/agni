#include "lowering/SourcePaths.hpp"
#include <cctype>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace Agni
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
        const auto k_UnsignedA = static_cast<unsigned char>(a);
        const auto k_UnsignedB = static_cast<unsigned char>(b);
        if (k_Windows && k_UnsignedA < 0x80 && k_UnsignedB < 0x80)
        {
            return std::tolower(k_UnsignedA) == std::tolower(k_UnsignedB);
        }
        return a == b;
    };
    for (auto entry = remap.rbegin(); entry != remap.rend(); ++entry)
    {
        const auto& [k_From, k_To] = *entry;
        if (k_From.empty() || k_From.size() > path.size())
        {
            continue;
        }
        bool match = true;
        for (size_t i = 0; i < k_From.size() && match; ++i)
        {
            match = k_Same(path[i], k_From[i]);
        }
        if (match && (path.size() == k_From.size() || k_Separator(k_From.back()) || k_Separator(path[k_From.size()])))
        {
            return k_To + path.substr(k_From.size());
        }
    }
    return path;
}
} // namespace Agni
