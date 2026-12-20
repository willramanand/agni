#ifndef AGNI_SRC_LINK_PARSE_DECIMAL_H_
#define AGNI_SRC_LINK_PARSE_DECIMAL_H_

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace Agni {

namespace link_internal {
inline std::optional<std::uint64_t> ParseBundleU64(std::string_view text,
                                                   std::uint64_t limit) {
  if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
    return std::nullopt;
  }
  std::uint64_t value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || ptr != text.data() + text.size() || value > limit) {
    return std::nullopt;
  }
  return value;
}
}  // namespace link_internal

}  // namespace Agni

#endif  // AGNI_SRC_LINK_PARSE_DECIMAL_H_
