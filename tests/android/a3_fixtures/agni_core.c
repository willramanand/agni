#include "agni_core.h"

#include <limits.h>
#include <stdint.h>

const uint32_t AGNI_CORE_AGNI_ABI_a3f01c9e = 0xA3F01C9EU;

static int32_t helper_internal_is_lower(uint8_t b)
{
    return b >= (uint8_t)'a' && b <= (uint8_t)'z';
}

int32_t agni_total(int64_t quantity, int64_t unit_price_cents, int64_t* out_total)
{
    if (out_total == NULL)
    {
        return AGNI_ERR_INVALID_ARG;
    }
    if (quantity < 0 || unit_price_cents < 0)
    {
        return AGNI_ERR_INVALID_ARG;
    }
    if (quantity == 0 || unit_price_cents == 0)
    {
        *out_total = 0;
        return AGNI_OK;
    }
    if (quantity > INT64_MAX / unit_price_cents)
    {
        return AGNI_ERR_OVERFLOW;
    }
    *out_total = quantity * unit_price_cents;
    return AGNI_OK;
}

int32_t agni_transform(const uint8_t* in_buf, size_t in_len, uint8_t* out_buf, size_t out_cap, size_t* out_written)
{
    if (out_written == NULL)
    {
        return AGNI_ERR_INVALID_ARG;
    }
    if (in_len == 0)
    {
        *out_written = 0;
        return AGNI_OK;
    }
    if (in_buf == NULL || out_buf == NULL)
    {
        return AGNI_ERR_INVALID_ARG;
    }
    if (out_cap < in_len)
    {
        *out_written = in_len;
        return AGNI_ERR_BUFFER_TOO_SMALL;
    }
    const uintptr_t in_start = (uintptr_t)in_buf;
    const uintptr_t out_start = (uintptr_t)out_buf;
    if (in_start != out_start)
    {
        const uintptr_t in_end = in_start + in_len;
        const uintptr_t out_end = out_start + in_len;
        if (in_end < in_start || out_end < out_start)
        {
            return AGNI_ERR_OVERFLOW;
        }
        if (in_start < out_end && out_start < in_end)
        {
            return AGNI_ERR_OVERLAP;
        }
    }
    for (size_t i = 0; i < in_len; ++i)
    {
        const uint8_t b = in_buf[i];
        out_buf[i] = helper_internal_is_lower(b) ? (uint8_t)(b - ('a' - 'A')) : b;
    }
    *out_written = in_len;
    return AGNI_OK;
}
