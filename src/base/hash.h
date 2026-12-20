#ifndef AGNI_SRC_BASE_HASH_H_
#define AGNI_SRC_BASE_HASH_H_

// Streaming and one-shot BLAKE3 fingerprints and keyed MACs.

#include <cstddef>
#include <string>
#include <string_view>

#include "base/digest.h"
#include "blake3.h"

namespace Agni {

constexpr size_t kHashSize = BLAKE3_OUT_LEN;
static_assert(Digest{}.size() == kHashSize);

// Streaming BLAKE3: Update() any number of times, then GetDigest(). GetDigest()
// does not consume the state, so more input may follow and a later GetDigest()
// covers everything so far.
class Hasher {
 public:
  Hasher();
  // Keyed mode (BLAKE3 KeyedHash): a MAC under `key`.
  explicit Hasher(const Digest& key);
  Hasher& Update(const void* data, size_t size);
  Hasher& Update(std::string_view bytes) {
    return Update(bytes.data(), bytes.size());
  }
  // Hash a decimal byte count, a colon and the exact bytes of the field.
  void UpdateField(std::string_view bytes);
  Digest GetDigest() const;
  std::string GetHexDigest() const;

 private:
  blake3_hasher state_{};
};

Digest HashBytes(std::string_view bytes);
Digest KeyedHash(const Digest& key, std::string_view bytes);
// Lower-case hex, 2 kDigits per byte (64 for a Digest).
std::string ToHex(const Digest& digest);
std::string HashHex(std::string_view bytes);

}  // namespace Agni

#endif  // AGNI_SRC_BASE_HASH_H_
