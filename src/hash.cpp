#include "hash.hpp"

#include <charconv>
#include <cstddef>
#include <string>
#include <string_view>

namespace crux {

Hasher::Hasher() {
    blake3_hasher_init(&state_);
}
Hasher::Hasher(const Digest& key) {
    blake3_hasher_init_keyed(&state_, key.data());
}
Hasher& Hasher::update(const void* data, size_t size) {
    blake3_hasher_update(&state_, data, size);
    return *this;
}
void Hasher::UpdateField(std::string_view bytes) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf) - 1, bytes.size());
    size_t len = ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0;
    buf[len++] = ':';
    update(buf, len).update(bytes);
}
Digest Hasher::digest() const {
    Digest out{};
    blake3_hasher_finalize(&state_, out.data(), out.size());
    return out;
}
std::string Hasher::hex_digest() const {
    return to_hex(digest());
}

Digest hash_bytes(std::string_view bytes) {
    return Hasher().update(bytes).digest();
}
Digest keyed_hash(const Digest& key, std::string_view bytes) {
    return Hasher(key).update(bytes).digest();
}
std::string to_hex(const Digest& digest) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(digest.size() * 2, '0');
    for (size_t i = 0; i < digest.size(); ++i) {
        out[2 * i] = digits[digest[i] >> 4];
        out[2 * i + 1] = digits[digest[i] & 15];
    }
    return out;
}
std::string hash_hex(std::string_view bytes) {
    return to_hex(hash_bytes(bytes));
}

} // namespace crux
