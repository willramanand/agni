#include "base/Digest.hpp"

#include <cstddef>

namespace Agni
{

auto DigestEqual(const Digest& a, const Digest& b) -> bool
{
    unsigned char difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        difference = static_cast<unsigned char>(difference | (a[i] ^ b[i]));
    }
    return difference == 0;
}

} // namespace Agni
