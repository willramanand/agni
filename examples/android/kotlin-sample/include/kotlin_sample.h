#ifndef AGNI_KOTLIN_SAMPLE_H
#define AGNI_KOTLIN_SAMPLE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Status codes: 0=ok, 1=invalid_arg, 2=overflow, 3=buffer_too_small, 4=cancelled */
int32_t ks_total(int64_t quantity, int64_t price_cents, int64_t* out_total);

int32_t ks_transform(
    const uint8_t* in_ptr,
    size_t in_len,
    uint8_t* out_ptr,
    size_t out_cap,
    size_t* out_len
);

#ifdef __cplusplus
}
#endif

#endif /* AGNI_KOTLIN_SAMPLE_H */
