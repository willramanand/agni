#include "base/Digest.hpp"

#include <array>
#include <type_traits>

static_assert(std::is_same_v<Agni::Digest, std::array<unsigned char, 32>>);

auto main() -> int
{
    Agni::Digest first{};
    if (!Agni::DigestEqual(first, first))
    {
        return 1;
    }
    auto second = first;
    for (auto& byte : second)
    {
        byte = 1;
        if (Agni::DigestEqual(first, second) || Agni::DigestEqual(second, first))
        {
            return 1;
        }
        byte = 0;
    }
    return 0;
}
