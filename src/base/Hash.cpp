#include "base/Hash.hpp"

#include <charconv>
#include <cstddef>
#include <string>
#include <string_view>
#include <system_error>

#include "base/Digest.hpp"
#include "blake3.h"

namespace Agni {

Hasher::Hasher() { blake3_hasher_init(&state_); }
Hasher::Hasher(const Digest& key) {
  blake3_hasher_init_keyed(&state_, key.data());
}
Hasher& Hasher::Update(const void* data, size_t size) {
  blake3_hasher_update(&state_, data, size);
  return *this;
}
void Hasher::UpdateField(std::string_view bytes) {
  char buf[32];
  const auto [ptr, ec] =
      std::to_chars(buf, buf + sizeof(buf) - 1, bytes.size());
  size_t len = ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0;
  buf[len++] = ':';
  Update(buf, len).Update(bytes);
}
Digest Hasher::GetDigest() const {
  Digest out{};
  blake3_hasher_finalize(&state_, out.data(), out.size());
  return out;
}
std::string Hasher::GetHexDigest() const { return ToHex(GetDigest()); }

Digest HashBytes(std::string_view bytes) {
  return Hasher().Update(bytes).GetDigest();
}
Digest KeyedHash(const Digest& key, std::string_view bytes) {
  return Hasher(key).Update(bytes).GetDigest();
}
std::string ToHex(const Digest& digest) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out(digest.size() * 2, '0');
  for (size_t i = 0; i < digest.size(); ++i) {
    out[2 * i] = kDigits[digest[i] >> 4];
    out[2 * i + 1] = kDigits[digest[i] & 15];
  }
  return out;
}
std::string HashHex(std::string_view bytes) { return ToHex(HashBytes(bytes)); }

}  // namespace Agni
