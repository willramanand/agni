#pragma once

#include <string_view>

namespace Agni
{

namespace LinkInternal
{
auto AsciiIContains(std::string_view haystack, std::string_view needle) -> bool;
auto AsciiIStartsWith(std::string_view text, std::string_view prefix) -> bool;
auto LinkIncrementalDisabledByEnv() -> bool;
} // namespace LinkInternal

} // namespace Agni
