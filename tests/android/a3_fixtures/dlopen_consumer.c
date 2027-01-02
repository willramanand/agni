#include "agni_core.h"

#include <dlfcn.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int32_t (*TotalFn)(int64_t, int64_t, int64_t*);
typedef int32_t (*TransformFn)(const uint8_t*, size_t, uint8_t*, size_t, size_t*);

int main(int argc, char** argv)
{
    const char* so_path = (argc > 1) ? argv[1] : "./libagni_core.so";
    void* handle = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL)
    {
        fprintf(stderr, "FAIL dlopen(%s): %s\n", so_path, dlerror());
        return 1;
    }

    const uint32_t* abi = (const uint32_t*)dlsym(handle, "AGNI_CORE_AGNI_ABI_a3f01c9e");
    TotalFn fn_total = (TotalFn)dlsym(handle, "agni_total");
    TransformFn fn_tx = (TransformFn)dlsym(handle, "agni_transform");
    if (abi == NULL || *abi == 0U || fn_total == NULL || fn_tx == NULL)
    {
        fprintf(stderr, "FAIL dlsym required export missing\n");
        dlclose(handle);
        return 1;
    }

    /* Internal helper must NOT be exported (hidden visibility + version script). */
    if (dlsym(handle, "helper_internal_is_lower") != NULL)
    {
        fprintf(stderr, "FAIL internal helper unexpectedly exported\n");
        dlclose(handle);
        return 1;
    }

    int64_t total = -1;
    int fails = 0;
    if (fn_total(12, 250, &total) != AGNI_OK || total != 3000)
    {
        fprintf(stderr, "FAIL dlopen total_normal\n");
        ++fails;
    }
    if (fn_total(INT64_MAX, 2, &total) != AGNI_ERR_OVERFLOW)
    {
        fprintf(stderr, "FAIL dlopen total_overflow\n");
        ++fails;
    }
    if (fn_total(-1, 5, &total) != AGNI_ERR_INVALID_ARG)
    {
        fprintf(stderr, "FAIL dlopen total_neg\n");
        ++fails;
    }
    if (fn_total(2, 3, NULL) != AGNI_ERR_INVALID_ARG)
    {
        fprintf(stderr, "FAIL dlopen total_null\n");
        ++fails;
    }

    size_t written = 999;
    if (fn_tx(NULL, 0, NULL, 0, &written) != AGNI_OK || written != 0)
    {
        fprintf(stderr, "FAIL dlopen tx_null_at_zero\n");
        ++fails;
    }
    const uint8_t src[] = {'h', 'e', 'l', 'l', 'o'};
    uint8_t dst[5] = {0};
    if (fn_tx(src, 5, dst, 4, &written) != AGNI_ERR_BUFFER_TOO_SMALL || written != 5)
    {
        fprintf(stderr, "FAIL dlopen tx_one_short\n");
        ++fails;
    }
    if (fn_tx(src, 5, dst, 5, &written) != AGNI_OK || written != 5 || memcmp(dst, "HELLO", 5) != 0)
    {
        fprintf(stderr, "FAIL dlopen tx_exact\n");
        ++fails;
    }

    dlclose(handle);
    if (fails != 0)
    {
        return 1;
    }
    printf("DLOPEN_CONSUMER_TEST: OK\n");
    return 0;
}
