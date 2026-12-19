#include "base/digest.h"

#include <array>
#include <type_traits>

static_assert(std::is_same_v<crux::Digest, std::array<unsigned char, 32>>);
