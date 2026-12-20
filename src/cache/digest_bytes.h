#ifndef AGNI_SRC_CACHE_DIGEST_BYTES_H_
#define AGNI_SRC_CACHE_DIGEST_BYTES_H_

#include <string>

#include "base/digest.h"

namespace crux::cache_internal {

inline std::string digest_bytes(const Digest& digest) {
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

}  // namespace crux::cache_internal

#endif  // AGNI_SRC_CACHE_DIGEST_BYTES_H_
