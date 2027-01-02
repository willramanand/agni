#ifndef AGNI_CORE_H
#define AGNI_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#if defined(__GNUC__) || defined(__clang__)
#define AGNI_CORE_API __attribute__((visibility("default")))
#else
#define AGNI_CORE_API
#endif

#define AGNI_CORE_ABI_SYMBOL AGNI_CORE_AGNI_ABI_a3f01c9e

    AGNI_CORE_API extern const uint32_t AGNI_CORE_AGNI_ABI_a3f01c9e;

    enum AgniStatus
    {
        AGNI_OK = 0,
        AGNI_ERR_INVALID_ARG = 1,
        AGNI_ERR_OVERFLOW = 2,
        AGNI_ERR_BUFFER_TOO_SMALL = 3,
        AGNI_ERR_OVERLAP = 4
    };

    /**
     * Checked total computation: out_total = quantity * unit_price_cents.
     * Rejects NULL out_total, negative quantity/price, and signed 64-bit overflow.
     */
    AGNI_CORE_API int32_t agni_total(int64_t quantity, int64_t unit_price_cents, int64_t* out_total);

    /**
     * Transforms input bytes into output buffer (ASCII uppercase transform for fixture parity).
     * Rules:
     * - out_written may be NULL only if rejected; here NULL out_written returns AGNI_ERR_INVALID_ARG.
     * - Zero length (in_len == 0): succeeds with *out_written = 0 even when in_buf == NULL or out_buf == NULL
     *   (unless out_written is NULL).
     * - Non-zero length with NULL in_buf or NULL out_buf: AGNI_ERR_INVALID_ARG.
     * - Exact capacity (out_cap == in_len): succeeds.
     * - One-byte-short (out_cap < in_len): AGNI_ERR_BUFFER_TOO_SMALL, *out_written = in_len.
     * - Overlapping non-identical buffers: AGNI_ERR_OVERLAP (in-place exact same pointer allowed).
     */
    AGNI_CORE_API int32_t agni_transform(const uint8_t* in_buf, size_t in_len, uint8_t* out_buf, size_t out_cap,
                                         size_t* out_written);

#ifdef __cplusplus
}
#endif

#endif /* AGNI_CORE_H */
