#pragma once

#include <cstdint>
#include <string_view>

#include "base/Hash.hpp"

namespace Agni
{

inline void VerdictField(Hasher& h, std::string_view sv)
{
    const uint64_t k_Len = static_cast<uint64_t>(sv.size());
    h.Update(&k_Len, sizeof(k_Len));
    if (!sv.empty())
    {
        h.Update(sv.data(), sv.size());
    }
}

inline void VerdictU64(Hasher& h, uint64_t v)
{
    h.Update(&v, sizeof(v));
}

} // namespace Agni
