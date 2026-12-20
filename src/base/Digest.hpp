#pragma once

#include <array>

namespace Agni
{

// A 32-byte BLAKE3 digest. The same representation holds a keyed hash key.
using Digest = std::array<unsigned char, 32>;

// Compare all bytes, including when the first byte differs.
auto DigestEqual(const Digest& a, const Digest& b) -> bool;

} // namespace Agni
