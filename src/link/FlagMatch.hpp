#pragma once

#include <string_view>

namespace Agni {

namespace link_internal {
bool AsciiIContains(std::string_view haystack, std::string_view needle);
bool AsciiIStartsWith(std::string_view text, std::string_view prefix);
bool LinkIncrementalDisabledByEnv();
}  // namespace link_internal

}  // namespace Agni
