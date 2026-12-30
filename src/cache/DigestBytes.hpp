#pragma once

#include <cstring>
#include <string>

#include "base/Digest.hpp"

namespace Agni::CacheInternal
{

inline auto DigestBytes(const Digest& digest) -> std::string
{
    std::string out(digest.size(), '\0');
    std::memcpy(out.data(), digest.data(), digest.size());
    return out;
}

} // namespace Agni::CacheInternal
