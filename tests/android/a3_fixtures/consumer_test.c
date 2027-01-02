#include "agni_core.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int check_int(const char* name, int32_t got, int32_t expected)
{
    if (got != expected)
    {
        fprintf(stderr, "FAIL %s: got %d expected %d\n", name, (int)got, (int)expected);
        return 1;
    }
    return 0;
}

static int check_i64(const char* name, int64_t got, int64_t expected)
{
    if (got != expected)
    {
        fprintf(stderr, "FAIL %s: got %lld expected %lld\n", name, (long long)got, (long long)expected);
        return 1;
    }
    return 0;
}

int main(void)
{
    int fails = 0;
    /* Reference ABI fingerprint symbol so stale headers fail to link. */
    if (AGNI_CORE_ABI_SYMBOL == 0U)
    {
        fprintf(stderr, "FAIL abi_symbol: zero\n");
        return 1;
    }

    /* agni_total tests: normal, zero, overflow, negative, null. */
    int64_t total = -1;
    fails += check_int("total_normal", agni_total(7, 199, &total), AGNI_OK);
    fails += check_i64("total_normal_val", total, 1393);

    fails += check_int("total_zero_qty", agni_total(0, INT64_MAX, &total), AGNI_OK);
    fails += check_i64("total_zero_qty_val", total, 0);

    fails += check_int("total_zero_price", agni_total(INT64_MAX, 0, &total), AGNI_OK);
    fails += check_i64("total_zero_price_val", total, 0);

    fails += check_int("total_overflow", agni_total(INT64_MAX / 2 + 2, 2, &total), AGNI_ERR_OVERFLOW);
    fails += check_int("total_overflow_max", agni_total(INT64_MAX, INT64_MAX, &total), AGNI_ERR_OVERFLOW);

    fails += check_int("total_neg_qty", agni_total(-1, 100, &total), AGNI_ERR_INVALID_ARG);
    fails += check_int("total_neg_price", agni_total(10, -5, &total), AGNI_ERR_INVALID_ARG);
    fails += check_int("total_both_neg", agni_total(-3, -4, &total), AGNI_ERR_INVALID_ARG);
    fails += check_int("total_null_out", agni_total(2, 3, NULL), AGNI_ERR_INVALID_ARG);

    /* agni_transform tests: zero, null-at-zero, exact, one-byte-short, overlap, null-nonzero, in-place. */
    size_t written = 999;
    fails += check_int("tx_null_at_zero", agni_transform(NULL, 0, NULL, 0, &written), AGNI_OK);
    fails += check_int("tx_null_at_zero_written", (int32_t)written, 0);

    const uint8_t src[] = {'a', 'b', 'C', '\0', 'z'};
    uint8_t out_exact[5] = {0};
    fails += check_int("tx_exact", agni_transform(src, sizeof(src), out_exact, sizeof(out_exact), &written), AGNI_OK);
    fails += check_int("tx_exact_written", (int32_t)written, 5);
    if (memcmp(out_exact, "ABC\0Z", 5) != 0)
    {
        fprintf(stderr, "FAIL tx_exact_bytes\n");
        ++fails;
    }

    uint8_t out_short[4] = {0};
    written = 0;
    fails += check_int("tx_one_short", agni_transform(src, sizeof(src), out_short, sizeof(out_short), &written),
                       AGNI_ERR_BUFFER_TOO_SMALL);
    fails += check_int("tx_one_short_needed", (int32_t)written, 5);

    uint8_t overlap[8] = {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'};
    fails += check_int("tx_overlap_fwd", agni_transform(overlap, 5, overlap + 2, 5, &written), AGNI_ERR_OVERLAP);
    fails += check_int("tx_overlap_bwd", agni_transform(overlap + 2, 5, overlap, 5, &written), AGNI_ERR_OVERLAP);

    uint8_t inplace[4] = {'x', 'y', 'z', '1'};
    fails += check_int("tx_inplace", agni_transform(inplace, 4, inplace, 4, &written), AGNI_OK);
    if (memcmp(inplace, "XYZ1", 4) != 0)
    {
        fprintf(stderr, "FAIL tx_inplace_bytes\n");
        ++fails;
    }

    fails += check_int("tx_null_in_nonzero", agni_transform(NULL, 3, out_exact, 5, &written), AGNI_ERR_INVALID_ARG);
    fails += check_int("tx_null_out_nonzero", agni_transform(src, 3, NULL, 5, &written), AGNI_ERR_INVALID_ARG);
    fails += check_int("tx_null_written", agni_transform(src, 0, out_exact, 5, NULL), AGNI_ERR_INVALID_ARG);

    if (fails != 0)
    {
        return 1;
    }
    printf("CONSUMER_TEST: OK\n");
    return 0;
}
