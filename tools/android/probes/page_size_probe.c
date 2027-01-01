/*
 * Android Runtime Page-Size Probe (A2-03 / QA-01)
 * Verifies sysconf(_SC_PAGESIZE), getpagesize(), and getauxval(AT_PAGESZ) agree and are
 * powers of two >= 4096 (supports both 4 KB and 16 KB page environments with zero hardcoded 4096).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

static int is_power_of_two(long v) {
    return v > 0 && (v & (v - 1)) == 0;
}

int main(void) {
    long sc_pagesize = sysconf(_SC_PAGESIZE);
    int get_pagesize = getpagesize();
    unsigned long aux_pagesz = getauxval(AT_PAGESZ);
    int consistent = (sc_pagesize > 0) &&
                     ((long)get_pagesize == sc_pagesize) &&
                     (aux_pagesz == 0UL || (long)aux_pagesz == sc_pagesize) &&
                     is_power_of_two(sc_pagesize) &&
                     sc_pagesize >= 4096;

    int mmap_ok = 0;
    int mprotect_ok = 0;
    if (consistent) {
        size_t len = (size_t)sc_pagesize;
        void* p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            volatile unsigned char* bytes = (volatile unsigned char*)p;
            bytes[0] = 0xA5;
            bytes[len - 1] = 0x5A;
            mmap_ok = (bytes[0] == 0xA5 && bytes[len - 1] == 0x5A);
            mprotect_ok = (mprotect(p, len, PROT_READ) == 0);
            munmap(p, len);
        }
    }

    int passed = consistent && mmap_ok && mprotect_ok;
    printf("{\n");
    printf("  \"schema\": 1,\n");
    printf("  \"sysconf_sc_pagesize\": %ld,\n", sc_pagesize);
    printf("  \"getpagesize\": %d,\n", get_pagesize);
    printf("  \"getauxval_at_pagesz\": %lu,\n", aux_pagesz);
    printf("  \"page_size_consistent\": %s,\n", consistent ? "true" : "false");
    printf("  \"is_16kb\": %s,\n", sc_pagesize == 16384 ? "true" : "false");
    printf("  \"mmap_rw_ok\": %s,\n", mmap_ok ? "true" : "false");
    printf("  \"mprotect_ro_ok\": %s,\n", mprotect_ok ? "true" : "false");
    printf("  \"passed\": %s\n", passed ? "true" : "false");
    printf("}\n");
    return passed ? 0 : 1;
}
