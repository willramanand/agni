#ifndef AGNI_SRC_CACHE_DIGEST_BYTES_H_
#define AGNI_SRC_CACHE_DIGEST_BYTES_H_

#include <string>

#include "base/Digest.hpp"

namespace Agni::cache_internal {

inline std::string DigestBytes(const Digest& digest) {
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

}  // namespace Agni::cache_internal

#endif  // AGNI_SRC_CACHE_DIGEST_BYTES_H_
