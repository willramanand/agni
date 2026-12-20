#ifndef AGNI_SRC_BASE_LENGTH_PREFIX_H_
#define AGNI_SRC_BASE_LENGTH_PREFIX_H_

#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace Agni {

// Cache wire records and type identities use a decimal byte count.
inline void AppendLengthPrefixed(std::string& out, std::string_view bytes) {
  char buf[32];
  const auto [ptr, ec] =
      std::to_chars(buf, buf + sizeof(buf) - 1, bytes.size());
  size_t len = ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0;
  buf[len++] = ':';
  out.append(buf, len);
  out.append(bytes);
}

// Consume one bounded byte string. Leave the unparsed suffix for the caller.
inline std::optional<std::string_view> TakeLengthPrefixed(std::string_view& cur,
                                                          size_t max_len) {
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

}  // namespace Agni

#endif  // AGNI_SRC_BASE_LENGTH_PREFIX_H_
