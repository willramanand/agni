#pragma once

#include <cstddef>
#include <string_view>

namespace Agni::Project
{

// RF2.d.5 (F-040): `[lib] deny-panic-from` / `agni check --deny-panic-from`
// entries (untrusted manifest / command line): at most this many, each a C
// identifier of at most 255 bytes.
inline constexpr size_t k_MaxPanicEntries = 4096;
inline auto ValidCSymbol(std::string_view name) -> bool
{
    if (name.empty() || name.size() > 255 || (name[0] >= '0' && name[0] <= '9'))
    {
        return false;
    }
    for (const char k_C : name)
    {
        if ((k_C < 'a' || k_C > 'z') && (k_C < 'A' || k_C > 'Z') && (k_C < '0' || k_C > '9') && k_C != '_')
        {
            return false;
        }
    }
    return true;
}

} // namespace Agni::Project
