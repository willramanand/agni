#ifndef AGNI_SRC_BASE_DIGEST_H_
#define AGNI_SRC_BASE_DIGEST_H_

#include <array>

namespace Agni {

// A 32-byte BLAKE3 digest. The same representation holds a keyed hash key.
using Digest = std::array<unsigned char, 32>;

// Compare all bytes, including when the first byte differs.
bool DigestEqual(const Digest& a, const Digest& b);

}  // namespace Agni

#endif  // AGNI_SRC_BASE_DIGEST_H_
