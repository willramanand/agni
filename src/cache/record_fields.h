#ifndef AGNI_SRC_CACHE_RECORD_FIELDS_H_
#define AGNI_SRC_CACHE_RECORD_FIELDS_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/manifest.h"

namespace Agni::cache_internal {

inline void HashField(Hasher& hasher, std::string_view bytes) {
  hasher.UpdateField(bytes);
}
inline void HashField(Hasher& hasher, const Digest& digest) {
  HashField(hasher,
            std::string_view(reinterpret_cast<const char*>(digest.data()),
                             digest.size()));
}
inline constexpr size_t kHexSize = 2 * k_HashSize;

// Exactly 64 lower-case hex digits.
inline std::optional<Digest> ParseHex(std::string_view text) {
  if (text.size() != kHexSize) {
    return std::nullopt;
  }
  Digest digest{};
  for (size_t i = 0; i < k_HashSize; ++i) {
    unsigned value = 0;
    for (size_t j = 0; j < 2; ++j) {
      const char c = text[2 * i + j];
      unsigned nibble = 0;
      if (c >= '0' && c <= '9') {
        nibble = static_cast<unsigned>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        nibble = static_cast<unsigned>(c - 'a' + 10);
      } else {
        return std::nullopt;
      }
      value = value * 16 + nibble;
    }
    digest[i] = static_cast<unsigned char>(value);
  }
  return digest;
}
// Decimal, no sign, no leading zero (except "0" itself), <= object_size_limit.
inline std::optional<uint64_t> ParseSize(std::string_view text) {
  if (text.empty() || text.size() > 13 || (text.size() > 1 && text[0] == '0')) {
    return std::nullopt;
  }
  uint64_t value = 0;
  for (char c : text) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    value = value * 10 + static_cast<uint64_t>(c - '0');
  }
  if (value > kObjectSizeLimit) {
    return std::nullopt;
  }
  return value;
}

}  // namespace Agni::cache_internal

#endif  // AGNI_SRC_CACHE_RECORD_FIELDS_H_
