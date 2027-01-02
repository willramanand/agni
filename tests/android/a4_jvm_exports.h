#ifndef AGNI_A4_JVM_EXPORTS_H
#define AGNI_A4_JVM_EXPORTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#if defined(_WIN32)
#define A4_API __declspec(dllexport)
#elif defined(__GNUC__)
#define A4_API __attribute__((visibility("default")))
#else
#define A4_API
#endif

    A4_API int64_t a4_total(int64_t qty, int64_t price_cents);
    A4_API int32_t a4_total_checked(int64_t qty, int64_t price_cents, int64_t* out_total);
    A4_API int32_t a4_utf8_len(const uint8_t* ptr, size_t len);
    A4_API int32_t a4_utf8_echo(const uint8_t* in_ptr, size_t in_len, uint8_t* out_ptr, size_t out_cap,
                                size_t* out_len);
    A4_API int32_t a4_utf8_ime_echo(const uint8_t* in_ptr, size_t in_len, uint8_t* out_ptr, size_t out_cap,
                                    size_t* out_len);
    A4_API int64_t a4_byte_sum(const uint8_t* ptr, size_t len);
    A4_API int32_t a4_buf_xor(uint8_t* ptr, size_t len, int32_t key);
    A4_API bool a4_flag_invert(bool value);

    // ABI check symbol
    A4_API extern const unsigned char A4_AGNI_ABI_CAFEBABE01234567;

#ifdef __cplusplus
}
#endif

#endif // AGNI_A4_JVM_EXPORTS_H
