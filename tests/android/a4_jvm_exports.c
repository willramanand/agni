#include "a4_jvm_exports.h"
#include "agni_jni_bridge.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

const unsigned char A4_AGNI_ABI_CAFEBABE01234567 = 1;

int64_t a4_total(int64_t qty, int64_t price_cents)
{
    int64_t out = 0;
    if (agni_jni_checked_mul_i64(qty, price_cents, &out) != AGNI_JNI_OK)
    {
        return -1;
    }
    return out;
}

int32_t a4_total_checked(int64_t qty, int64_t price_cents, int64_t* out_total)
{
    if (!out_total || qty < 0 || price_cents < 0)
    {
        return (int32_t)AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    return (int32_t)agni_jni_checked_mul_i64(qty, price_cents, out_total);
}

int32_t a4_utf8_len(const uint8_t* ptr, size_t len)
{
    (void)ptr;
    if (len > (size_t)INT32_MAX)
    {
        return -1;
    }
    return (int32_t)len;
}

int32_t a4_utf8_echo(const uint8_t* in_ptr, size_t in_len, uint8_t* out_ptr, size_t out_cap, size_t* out_len)
{
    if (!out_ptr || !out_len)
    {
        return (int32_t)AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (in_len > out_cap)
    {
        return (int32_t)AGNI_JNI_ERR_OVERFLOW;
    }
    if (in_len > 0)
    {
        memcpy(out_ptr, in_ptr, in_len);
    }
    *out_len = in_len;
    return (int32_t)AGNI_JNI_OK;
}

int32_t a4_utf8_ime_echo(const uint8_t* in_ptr, size_t in_len, uint8_t* out_ptr, size_t out_cap, size_t* out_len)
{
    return a4_utf8_echo(in_ptr, in_len, out_ptr, out_cap, out_len);
}

int64_t a4_byte_sum(const uint8_t* ptr, size_t len)
{
    int64_t sum = 0;
    for (size_t i = 0; i < len; ++i)
    {
        sum += (int64_t)ptr[i];
    }
    return sum;
}

int32_t a4_buf_xor(uint8_t* ptr, size_t len, int32_t key)
{
    const uint8_t k = (uint8_t)(key & 0xFF);
    int32_t sum = 0;
    for (size_t i = 0; i < len; ++i)
    {
        ptr[i] ^= k;
        sum += (int32_t)ptr[i];
    }
    return sum;
}

bool a4_flag_invert(bool value)
{
    return !value;
}
