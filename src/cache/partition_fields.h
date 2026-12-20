#ifndef AGNI_SRC_CACHE_PARTITION_FIELDS_H_
#define AGNI_SRC_CACHE_PARTITION_FIELDS_H_

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <optional>
#include <string_view>
#include <system_error>

namespace crux::cache_internal {

inline std::optional<std::string_view> take_len_prefixed_sv(
    std::string_view& cur, size_t max_len) {
  const size_t colon = cur.find(':');
  if (colon == std::string_view::npos || colon == 0) {
    return std::nullopt;
  }
  const std::string_view len_sv = cur.substr(0, colon);
  size_t len = 0;
  const auto [ptr, ec] =
      std::from_chars(len_sv.data(), len_sv.data() + len_sv.size(), len);
  if (ec != std::errc{} || ptr != len_sv.data() + len_sv.size() ||
      len > max_len) {
    return std::nullopt;
  }
  cur.remove_prefix(colon + 1);
  if (len > cur.size()) {
    return std::nullopt;
  }
  const std::string_view out = cur.substr(0, len);
  cur.remove_prefix(len);
  return out;
}

}  // namespace crux::cache_internal

#endif  // AGNI_SRC_CACHE_PARTITION_FIELDS_H_
