#ifndef AGNI_SRC_BASE_DIGEST_H_
#define AGNI_SRC_BASE_DIGEST_H_

#include <array>

namespace crux {

// A 32-byte BLAKE3 digest. The same representation holds a keyed hash key.
using Digest = std::array<unsigned char, 32>;

// Compare all bytes, including when the first byte differs.
bool DigestEqual(const Digest& a, const Digest& b);

}  // namespace crux

#endif  // AGNI_SRC_BASE_DIGEST_H_
