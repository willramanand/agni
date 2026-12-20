#ifndef AGNI_SRC_LINK_FLAG_MATCH_H_
#define AGNI_SRC_LINK_FLAG_MATCH_H_

#include <string_view>

namespace crux {

namespace link_internal {
bool AsciiIContains(std::string_view haystack, std::string_view needle);
bool AsciiIStartsWith(std::string_view text, std::string_view prefix);
bool LinkIncrementalDisabledByEnv();
}  // namespace link_internal

}  // namespace crux

#endif  // AGNI_SRC_LINK_FLAG_MATCH_H_
