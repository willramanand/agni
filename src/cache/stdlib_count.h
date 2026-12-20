#ifndef AGNI_SRC_CACHE_STDLIB_COUNT_H_
#define AGNI_SRC_CACHE_STDLIB_COUNT_H_

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace crux::cache_internal {

inline std::optional<uint64_t> parse_u64(std::string_view text,
                                         uint64_t limit) {
  if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
    return std::nullopt;
  }
  uint64_t value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || ptr != text.data() + text.size() || value > limit) {
    return std::nullopt;
  }
  return value;
}

}  // namespace crux::cache_internal

#endif  // AGNI_SRC_CACHE_STDLIB_COUNT_H_
