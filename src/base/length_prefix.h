#ifndef AGNI_SRC_BASE_LENGTH_PREFIX_H_
#define AGNI_SRC_BASE_LENGTH_PREFIX_H_

#include <charconv>
#include <cstddef>
#include <string>
#include <string_view>
#include <system_error>

namespace crux {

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

}  // namespace crux

#endif  // AGNI_SRC_BASE_LENGTH_PREFIX_H_
