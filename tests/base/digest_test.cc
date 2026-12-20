#include "base/digest.h"

#include <array>
#include <type_traits>

static_assert(std::is_same_v<crux::Digest, std::array<unsigned char, 32>>);

int main() {
  crux::Digest first{};
  if (!crux::DigestEqual(first, first)) return 1;
  auto second = first;
  for (auto& byte : second) {
    byte = 1;
    if (crux::DigestEqual(first, second) || crux::DigestEqual(second, first))
      return 1;
    byte = 0;
  }
  return 0;
}
