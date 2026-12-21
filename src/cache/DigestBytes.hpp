#pragma once

#include <string>

#include "base/Digest.hpp"

namespace Agni::CacheInternal
{

inline auto DigestBytes(const Digest& digest) -> std::string
{
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

} // namespace Agni::CacheInternal
