#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Manifest.hpp"

namespace Agni::CacheInternal
{

inline void HashField(Hasher& hasher, std::string_view bytes)
{
    hasher.UpdateField(bytes);
}
inline void HashField(Hasher& hasher, const Digest& digest)
{
    std::array<char, k_HashSize> bytes{};
    std::memcpy(bytes.data(), digest.data(), digest.size());
    HashField(hasher, std::string_view(bytes.data(), bytes.size()));
}
inline constexpr size_t k_HexSize = 2 * k_HashSize;

// Exactly 64 lower-case hex digits.
inline auto ParseHex(std::string_view text) -> std::optional<Digest>
{
    if (text.size() != k_HexSize)
    {
        return std::nullopt;
    }
    Digest digest{};
    for (size_t i = 0; i < k_HashSize; ++i)
    {
        unsigned value = 0;
        for (size_t j = 0; j < 2; ++j)
        {
            const char k_C = text[2 * i + j];
            unsigned nibble = 0;
            if (k_C >= '0' && k_C <= '9')
            {
                nibble = static_cast<unsigned>(k_C - '0');
            }
            else if (k_C >= 'a' && k_C <= 'f')
            {
                nibble = static_cast<unsigned>(k_C - 'a' + 10);
            }
            else
            {
                return std::nullopt;
            }
            value = value * 16 + nibble;
        }
        digest[i] = static_cast<unsigned char>(value);
    }
    return digest;
}
// Decimal, no sign, no leading zero (except "0" itself), <= object_size_limit.
inline auto ParseSize(std::string_view text) -> std::optional<uint64_t>
{
    if (text.empty() || text.size() > 13 || (text.size() > 1 && text[0] == '0'))
    {
        return std::nullopt;
    }
    uint64_t value = 0;
    for (const char k_C : text)
    {
        if (k_C < '0' || k_C > '9')
        {
            return std::nullopt;
        }
        value = value * 10 + static_cast<uint64_t>(k_C - '0');
    }
    if (value > k_ObjectSizeLimit)
    {
        return std::nullopt;
    }
    return value;
}

} // namespace Agni::CacheInternal
