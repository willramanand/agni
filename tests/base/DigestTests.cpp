#include "base/Digest.hpp"

#include <array>
#include <type_traits>

static_assert(std::is_same_v<Agni::Digest, std::array<unsigned char, 32>>);

auto main() -> int
{
    const Agni::Digest k_First{};
    if (!Agni::DigestEqual(k_First, k_First))
    {
        return 1;
    }
    auto second = k_First;
    for (auto& byte : second)
    {
        byte = 1;
        if (Agni::DigestEqual(k_First, second) || Agni::DigestEqual(second, k_First))
        {
            return 1;
        }
        byte = 0;
    }
    return 0;
}
