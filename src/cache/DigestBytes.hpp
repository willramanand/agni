#pragma once

#include <string>

#include "base/Digest.hpp"

namespace Agni::cache_internal {

inline std::string DigestBytes(const Digest& digest) {
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

}  // namespace Agni::cache_internal
