#include "base/Hash.hpp"

#include <charconv>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <system_error>

#include "base/Digest.hpp"
#include "blake3.h"

namespace Agni
{

Hasher::Hasher()
{
    blake3_hasher_init(&m_State);
}
Hasher::Hasher(const Digest& key)
{
    blake3_hasher_init_keyed(&m_State, key.data());
}
auto Hasher::Update(const void* data, size_t size) -> Hasher&
{
    blake3_hasher_update(&m_State, data, size);
    return *this;
}
void Hasher::UpdateField(std::string_view bytes)
{
    char buf[64];
    const auto [k_Ptr, k_Ec] = std::to_chars(buf, buf + sizeof(buf) - 1, bytes.size());
    size_t len = k_Ec == std::errc{} ? static_cast<size_t>(k_Ptr - buf) : 0;
    buf[len++] = ':';
    if (bytes.empty())
    {
        Update(buf, len);
        return;
    }
    if (bytes.size() <= sizeof(buf) - len)
    {
        std::memcpy(buf + len, bytes.data(), bytes.size());
        Update(buf, len + bytes.size());
        return;
    }
    Update(buf, len).Update(bytes);
}
auto Hasher::GetDigest() const -> Digest
{
    Digest out{};
    blake3_hasher_finalize(&m_State, out.data(), out.size());
    return out;
}
auto Hasher::GetHexDigest() const -> std::string
{
    return ToHex(GetDigest());
}

auto HashBytes(std::string_view bytes) -> Digest
{
    return Hasher().Update(bytes).GetDigest();
}
auto KeyedHash(const Digest& key, std::string_view bytes) -> Digest
{
    return Hasher(key).Update(bytes).GetDigest();
}
auto ToHex(const Digest& digest) -> std::string
{
    static constexpr char k_Digits[] = "0123456789abcdef";
    const size_t k_HexLen = digest.size() * 2;
    std::string out;
    out.resize_and_overwrite(k_HexLen,
                             [&](char* buf, size_t) noexcept -> size_t
                             {
                                 for (size_t i = 0; i < digest.size(); ++i)
                                 {
                                     const unsigned int k_Byte = digest[i];
                                     buf[2 * i] = k_Digits[k_Byte >> 4U];
                                     buf[2 * i + 1] = k_Digits[k_Byte & 15U];
                                 }
                                 return k_HexLen;
                             });
    return out;
}
auto HashHex(std::string_view bytes) -> std::string
{
    return ToHex(HashBytes(bytes));
}

} // namespace Agni
