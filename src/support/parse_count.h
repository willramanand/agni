#ifndef AGNI_SRC_SUPPORT_PARSE_COUNT_H_
#define AGNI_SRC_SUPPORT_PARSE_COUNT_H_

#include <cstddef>
#include <optional>
#include <string>

namespace crux {

// Decimal count without sign or separators; nullopt when malformed or above
// SIZE_MAX.
std::optional<size_t> parse_count(const std::string& text);

}  // namespace crux

#endif  // AGNI_SRC_SUPPORT_PARSE_COUNT_H_
