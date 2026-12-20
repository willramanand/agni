#include "platform/InputLimits.hpp"

#include <cstddef>
#include <cstdio>
#include <limits>
#include <string>

#include "platform/Environment.hpp"

namespace
{

constexpr char k_Variable[] = "AGNI_TEST_INPUT_LIMIT";

auto Check(const std::string& text, size_t ceiling, size_t expected) -> bool
{
    if (!Agni::ProcessVariable(k_Variable, text).Apply())
    {
        std::fputs("Cannot set the input limit variable\n", stderr);
        return false;
    }
    const auto k_Actual = Agni::ReadLoweredLimit(k_Variable, ceiling);
    if (k_Actual == expected)
    {
        return true;
    }
    std::fprintf(stderr, "Limit '%s' with ceiling %zu gave %zu, expected %zu\n", text.c_str(), ceiling, k_Actual,
                 expected);
    return false;
}

} // namespace

auto main() -> int
{
    constexpr auto k_Max = std::numeric_limits<size_t>::max();
    std::string overflow = std::to_string(k_Max);
    ++overflow.back(); // Unsigned size maxima end in 5 on supported platforms.
    if (!Agni::ProcessVariable(k_Variable).Apply() || Agni::ReadLoweredLimit(k_Variable, 7) != 7)
    {
        return 1;
    }
    return Check("", 7, 7) && Check("0", 7, 0) && Check("005", 7, 5) && Check("-1", 7, 7) && Check("1x", 7, 7) &&
                   Check("8", 7, 7) && Check(std::to_string(k_Max), k_Max, k_Max) && Check(overflow, k_Max, k_Max) &&
                   Check(std::string(128, '9'), k_Max, k_Max)
               ? 0
               : 1;
}
