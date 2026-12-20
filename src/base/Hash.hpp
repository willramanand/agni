#pragma once

// Streaming and one-shot BLAKE3 fingerprints and keyed MACs.

#include <cstddef>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "blake3.h"

namespace Agni
{

constexpr size_t k_HashSize = BLAKE3_OUT_LEN;
static_assert(Digest{}.size() == k_HashSize);

// Streaming BLAKE3: Update() any number of times, then GetDigest(). GetDigest()
// does not consume the state, so more input may follow and a later GetDigest()
// covers everything so far.
class Hasher
{
public:
    Hasher();
    // Keyed mode (BLAKE3 KeyedHash): a MAC under `key`.
    explicit Hasher(const Digest& key);
    auto Update(const void* data, size_t size) -> Hasher&;
    auto Update(std::string_view bytes) -> Hasher&
    {
        return Update(bytes.data(), bytes.size());
    }
    // Hash a decimal byte count, a colon and the exact bytes of the field.
    void UpdateField(std::string_view bytes);
    [[nodiscard]]
    auto GetDigest() const -> Digest;
    [[nodiscard]]
    auto GetHexDigest() const -> std::string;

private:
    blake3_hasher m_State{};
};

auto HashBytes(std::string_view bytes) -> Digest;
auto KeyedHash(const Digest& key, std::string_view bytes) -> Digest;
// Lower-case hex, 2 kDigits per byte (64 for a Digest).
auto ToHex(const Digest& digest) -> std::string;
auto HashHex(std::string_view bytes) -> std::string;

} // namespace Agni
