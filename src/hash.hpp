#pragma once

// Streaming and one-shot BLAKE3 fingerprints and keyed MACs.

#include "base/digest.h"
#include "blake3.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace crux {

constexpr size_t hash_size = BLAKE3_OUT_LEN;
static_assert(Digest{}.size() == hash_size);

// Streaming BLAKE3: update() any number of times, then digest(). digest() does not consume the
// state, so more input may follow and a later digest() covers everything so far.
class Hasher {
  public:
    Hasher();
    // Keyed mode (BLAKE3 keyed_hash): a MAC under `key`.
    explicit Hasher(const Digest& key);
    Hasher& update(const void* data, size_t size);
    Hasher& update(std::string_view bytes) {
        return update(bytes.data(), bytes.size());
    }
    // Hash a decimal byte count, a colon and the exact bytes of the field.
    void UpdateField(std::string_view bytes);
    Digest digest() const;
    std::string hex_digest() const;

  private:
    blake3_hasher state_{};
};

Digest hash_bytes(std::string_view bytes);
Digest keyed_hash(const Digest& key, std::string_view bytes);
// Lower-case hex, 2 digits per byte (64 for a Digest).
std::string to_hex(const Digest& digest);
std::string hash_hex(std::string_view bytes);

} // namespace crux
