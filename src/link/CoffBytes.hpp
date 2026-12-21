#pragma once

#include <cstdint>

namespace Agni
{

namespace LinkInternal
{
inline auto ReadLe16(const unsigned char* p) -> std::uint16_t
{
    return static_cast<std::uint16_t>(static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U));
}

inline auto ReadLe16(const char* p) -> std::uint16_t
{
    return static_cast<std::uint16_t>(static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) |
                                      (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8U));
}

inline auto ReadLe32(const unsigned char* p) -> std::uint32_t
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
           (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

inline auto ReadLe32(const char* p) -> std::uint32_t
{
    return static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[3])) << 24U);
}
} // namespace LinkInternal

} // namespace Agni
