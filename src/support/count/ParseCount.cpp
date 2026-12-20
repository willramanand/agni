#include "support/count/ParseCount.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace Agni
{

[[nodiscard]]
auto ParseCount(std::string_view text) noexcept -> std::optional<std::size_t>
{
    if (text.empty())
    {
        return std::nullopt;
    }
    std::size_t value = 0;
    for (const char k_Character : text)
    {
        if (k_Character < '0' || k_Character > '9')
        {
            return std::nullopt;
        }
        const auto k_Digit = static_cast<std::size_t>(k_Character - '0');
        if (value > (SIZE_MAX - k_Digit) / 10)
        {
            return std::nullopt;
        }
        value = value * 10 + k_Digit;
    }
    return value;
}

} // namespace Agni
