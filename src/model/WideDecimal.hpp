#pragma once

#include <string>

#include "model/WideConstant.hpp"

namespace Agni
{

// Spell the signed remainder one digit at a time. Negating the full value
// would overflow for the lowest representable intermediate.
inline auto WideDecimal(Wide n) -> std::string
{
    if (n == 0)
    {
        return "0";
    }
    const bool k_Negative = n < 0;
    std::string digits;
    for (; n != 0; n /= 10)
    {
        const auto k_Digit = static_cast<int>(n % 10);
        digits.push_back(static_cast<char>('0' + (k_Digit < 0 ? -k_Digit : k_Digit)));
    }
    if (k_Negative)
    {
        digits.push_back('-');
    }
    return {digits.rbegin(), digits.rend()};
}

} // namespace Agni
