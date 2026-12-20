#ifndef AGNI_SRC_CACHE_PRODUCT_STREAM_H_
#define AGNI_SRC_CACHE_PRODUCT_STREAM_H_

#include <cstdint>
#include <filesystem>
#include <optional>

#include "base/Hash.hpp"

namespace Agni::cache_internal {

struct Streamed {
  uint64_t size = 0;  // bytes hashed (at most the limit)
  bool more = false;  // the file holds bytes past the limit
};
// Streams the first `limit` bytes of a regular file (checked without following
// a link) into `hasher`; nothing when the file is not regular or unreadable.
// Never reads more than limit + 1. `also` (optional) is fed the same bytes (P2
// b1: two digests from one read).
std::optional<Streamed> StreamFile(Hasher& hasher,
                                   const std::filesystem::path& file,
                                   uint64_t limit, Hasher* also = nullptr,
                                   uint64_t* bytes_streamed = nullptr);

}  // namespace Agni::cache_internal

#endif  // AGNI_SRC_CACHE_PRODUCT_STREAM_H_
