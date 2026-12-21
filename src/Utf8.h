// clang-format Language: C
#pragma once

#include <stddef.h>
#include <stdint.h>

/* Strict UTF-8 scalar operations (RFC 3629). No allocation or locale state.
   A nonempty input must point to at least length readable bytes. */
typedef struct CruxUtf8Scalar
{
    uint32_t value; /* NOLINT(readability-identifier-naming) -- C ABI field name. */
    size_t width;   /* NOLINT(readability-identifier-naming) -- C ABI field name. */
} CruxUtf8Scalar;

// NOLINTNEXTLINE(modernize-use-trailing-return-type,readability-identifier-naming) -- C ABI requires C syntax.
static inline CruxUtf8Scalar crux_utf8_decode(const unsigned char* bytes, size_t length)
{
    CruxUtf8Scalar result = {0, 0};
    if (length == 0)
    {
        return result;
    }
    const unsigned k_First = bytes[0];
    if (k_First < 0x80)
    {
        result.value = k_First;
        result.width = 1;
        return result;
    }
    const size_t k_Width = k_First >= 0xc2 && k_First <= 0xdf   ? 2
                           : k_First >= 0xe0 && k_First <= 0xef ? 3
                           : k_First >= 0xf0 && k_First <= 0xf4 ? 4
                                                                : 0;
    if (k_Width == 0 || length < k_Width)
    {
        return result;
    }
    uint32_t value = k_First & ((1u << (7 - k_Width)) - 1u);
    for (size_t i = 1; i < k_Width; ++i)
    {
        const unsigned k_Next = bytes[i];
        if ((k_Next & 0xc0u) != 0x80u)
        {
            return result;
        }
        value = (value << 6u) | (k_Next & 0x3fu);
    }
    if ((k_Width == 3 && value < 0x800) || (k_Width == 4 && value < 0x10000) || value > 0x10ffff ||
        (value >= 0xd800 && value <= 0xdfff))
    {
        return result;
    }
    result.value = value;
    result.width = k_Width;
    return result;
}

/* Bytes of the maximal ill-formed subpart at bytes (Unicode 3.9 "U+FFFD Substitution of
   Maximal Subparts"): the longest prefix that starts a well-formed sequence but cannot finish
   it, or 1 when bytes[0] starts none. 0 when length is 0 or a well-formed sequence starts there.
   A lossy decoder emits one U+FFFD per subpart (reference for std String.from_utf8_lossy). */
// NOLINTNEXTLINE(modernize-use-trailing-return-type,readability-identifier-naming) -- C ABI requires C syntax.
static inline size_t crux_utf8_maximal_subpart(const unsigned char* bytes, size_t length)
{
    if (length == 0 || crux_utf8_decode(bytes, length).width != 0)
    {
        return 0;
    }
    const unsigned k_First = bytes[0];
    unsigned low = 0x80;
    unsigned high = 0xbf;
    size_t width = 0;
    if (k_First >= 0xc2 && k_First <= 0xdf)
    {
        width = 2;
    }
    else if (k_First >= 0xe0 && k_First <= 0xef)
    {
        width = 3;
        low = k_First == 0xe0 ? 0xa0 : 0x80;
        high = k_First == 0xed ? 0x9f : 0xbf;
    }
    else if (k_First >= 0xf0 && k_First <= 0xf4)
    {
        width = 4;
        low = k_First == 0xf0 ? 0x90 : 0x80;
        high = k_First == 0xf4 ? 0x8f : 0xbf;
    }
    else
    {
        return 1;
    }
    size_t taken = 1;
    while (taken < width && taken < length)
    {
        const unsigned k_Next = bytes[taken];
        const unsigned k_Min = taken == 1 ? low : 0x80u;
        const unsigned k_Max = taken == 1 ? high : 0xbfu;
        if (k_Next < k_Min || k_Next > k_Max)
        {
            break;
        }
        ++taken;
    }
    return taken;
}

typedef struct CruxUtf8Validation
{
    int valid;           /* NOLINT(readability-identifier-naming) -- C ABI field name. */
    size_t error_offset; /* NOLINT(readability-identifier-naming) -- C ABI field name. */
    size_t scalar_count; /* NOLINT(readability-identifier-naming) -- C ABI field name. */
} CruxUtf8Validation;

/* On error, error_offset starts the first invalid sequence. scalar_count is
   the count in the valid prefix. On success, error_offset equals length. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type,readability-identifier-naming) -- C ABI requires C syntax.
static inline CruxUtf8Validation crux_utf8_validate(const unsigned char* bytes, size_t length)
{
    CruxUtf8Validation result = {1, 0, 0};
    while (result.error_offset < length)
    {
        if (bytes[result.error_offset] < 0x80)
        {
            ++result.error_offset;
            ++result.scalar_count;
            continue;
        }
        const CruxUtf8Scalar k_Scalar = crux_utf8_decode(bytes + result.error_offset, length - result.error_offset);
        if (k_Scalar.width == 0)
        {
            result.valid = 0;
            return result;
        }
        result.error_offset += k_Scalar.width;
        ++result.scalar_count;
    }
    return result;
}

/* bytes must point to four writable bytes. Invalid scalar values write nothing. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type,readability-identifier-naming) -- C ABI requires C syntax.
static inline size_t crux_utf8_encode(uint32_t value, unsigned char* bytes)
{
    if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
    {
        return 0;
    }
    if (value < 0x80)
    {
        /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
        bytes[0] = (unsigned char)value;
        return 1;
    }
    if (value < 0x800)
    {
        /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
        bytes[0] = (unsigned char)(0xc0u | (value >> 6u));
        /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
        bytes[1] = (unsigned char)(0x80u | (value & 0x3fu));
        return 2;
    }
    if (value < 0x10000)
    {
        /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
        bytes[0] = (unsigned char)(0xe0u | (value >> 12u));
        /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
        bytes[1] = (unsigned char)(0x80u | ((value >> 6u) & 0x3fu));
        /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
        bytes[2] = (unsigned char)(0x80u | (value & 0x3fu));
        return 3;
    }
    /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
    bytes[0] = (unsigned char)(0xf0u | (value >> 18u));
    /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
    bytes[1] = (unsigned char)(0x80u | ((value >> 12u) & 0x3fu));
    /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
    bytes[2] = (unsigned char)(0x80u | ((value >> 6u) & 0x3fu));
    /* NOLINTNEXTLINE(modernize-avoid-c-style-cast) -- C17 header cast. */
    bytes[3] = (unsigned char)(0x80u | (value & 0x3fu));
    return 4;
}

/* Requires already-valid UTF-8. Offsets are bytes, never character indices. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type,readability-identifier-naming) -- C ABI requires C syntax.
static inline int crux_utf8_boundary(const unsigned char* bytes, size_t length, size_t offset)
{
    return offset == length || (offset < length && (bytes[offset] & 0xc0u) != 0x80u);
}
