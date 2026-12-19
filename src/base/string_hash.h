#ifndef AGNI_SRC_BASE_STRING_HASH_H_
#define AGNI_SRC_BASE_STRING_HASH_H_

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "base/interner.h"

namespace crux {

struct StringHash {
  // Heterogeneous lookup requires this exact standard library spelling.
  // NOLINTNEXTLINE(readability-identifier-naming)
  using is_transparent = void;
  size_t operator()(std::string_view sv) const noexcept {
    return std::hash<std::string_view>{}(sv);
  }
  size_t operator()(const std::string& s) const noexcept {
    return std::hash<std::string_view>{}(s);
  }
  size_t operator()(const char* s) const noexcept {
    return std::hash<std::string_view>{}(s);
  }
  size_t operator()(InternedString s) const noexcept {
    return std::hash<std::string_view>{}(s.str());
  }
};
template <typename Value>
using StringUnorderedMap =
    std::unordered_map<std::string, Value, StringHash, std::equal_to<>>;

}  // namespace crux

#endif  // AGNI_SRC_BASE_STRING_HASH_H_
