#include "support/count/ParseCount.hpp"

#include <array>
#include <cstddef>
#include <limits>
#include <string>

auto main() -> int
{
    constexpr auto k_Limit = std::numeric_limits<std::size_t>::max();
    constexpr std::array<std::size_t, 7> k_Valid{0, 1, 9, 10, k_Limit / 10, k_Limit - 1, k_Limit};
    for (const auto k_Value : k_Valid)
    {
        const auto k_Text = std::to_string(k_Value);
        if (crux::parse_count(k_Text) != k_Value || crux::parse_count("000" + k_Text) != k_Value)
        {
            return 1;
        }
    }

    auto overflow = std::to_string(k_Limit);
    // SIZE_MAX is a power of two minus one and its final digit is never nine.
    ++overflow.back();
    if (crux::parse_count(overflow) || crux::parse_count(std::to_string(k_Limit) + "0"))
    {
        return 2;
    }

    const std::array<std::string, 10> k_Invalid{
        "", "+1", "-1", " 1", "1 ", "1_0", "1.0", "99x", std::string{"1\0", 2}, "\xFF"};
    for (const auto& text : k_Invalid)
    {
        if (crux::parse_count(text))
        {
            return 3;
        }
    }

    return 0;
}
