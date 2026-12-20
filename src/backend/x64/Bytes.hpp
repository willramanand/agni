#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Agni::X64
{

// COFF, ELF, CodeView and DWARF records are always little endian.

inline auto RoundUpU64(uint64_t value, uint64_t align) -> uint64_t
{
    if (align <= 1)
    {
        return value;
    }
    return (value + align - 1) / align * align;
}

inline void AppendLe16(std::vector<uint8_t>& out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
}
inline void AppendLe32(std::vector<uint8_t>& out, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i)
    {
        out.push_back(static_cast<uint8_t>((v >> (i * 8U)) & 0xFFU));
    }
}
inline void AppendLe64(std::vector<uint8_t>& out, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i)
    {
        out.push_back(static_cast<uint8_t>((v >> (i * 8U)) & 0xFFU));
    }
}
inline void PatchLe32(std::vector<uint8_t>& out, size_t offset, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i)
    {
        out[offset + i] = static_cast<uint8_t>((v >> (i * 8U)) & 0xFFU);
    }
}
inline void AppendUleb128(std::vector<uint8_t>& out, uint64_t v)
{
    do
    {
        uint8_t b = static_cast<uint8_t>(v & 0x7FU);
        v >>= 7U;
        if (v != 0)
        {
            b |= 0x80U;
        }
        out.push_back(b);
    } while (v != 0);
}
inline void AppendSleb128(std::vector<uint8_t>& out, int64_t v)
{
    bool more = true;
    while (more)
    {
        uint8_t b = static_cast<uint8_t>(v & 0x7F);
        v >>= 7;
        const bool k_Sign = (b & 0x40U) != 0;
        if ((v == 0 && !k_Sign) || (v == -1 && k_Sign))
        {
            more = false;
        }
        else
        {
            b |= 0x80U;
        }
        out.push_back(b);
    }
}

} // namespace Agni::X64
