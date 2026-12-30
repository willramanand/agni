#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace Agni::CacheInternal
{

inline auto ParseU64(std::string_view text, uint64_t limit) -> std::optional<uint64_t>
{
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0'))
    {
        return std::nullopt;
    }
    uint64_t value = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (k_Ec != std::errc{} || k_Ptr != text.data() + text.size() || value > limit)
    {
        return std::nullopt;
    }
    return value;
}

} // namespace Agni::CacheInternal
