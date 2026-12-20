#include "base/digest.h"

#include <cstddef>

namespace crux {

bool DigestEqual(const Digest& a, const Digest& b) {
  unsigned char difference = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    difference = static_cast<unsigned char>(difference | (a[i] ^ b[i]));
  }
  return difference == 0;
}

}  // namespace crux
