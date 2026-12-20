#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace Agni
{

namespace LinkInternal
{
inline auto ParseBundleU64(std::string_view text, std::uint64_t limit) -> std::optional<std::uint64_t>
{
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0'))
    {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (k_Ec != std::errc{} || k_Ptr != text.data() + text.size() || value > limit)
    {
        return std::nullopt;
    }
    return value;
}
} // namespace LinkInternal

} // namespace Agni
