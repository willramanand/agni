// Agni Android Bionic runtime: page size & allocation shim (A2-03).
// Queries OS page granularity dynamically via sysconf(_SC_PAGESIZE); zero hardcoded 4096.

#include "android_runtime.h"

#include <errno.h>
#include <limits.h>
#include <stdalign.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static size_t g_cached_page_size = 0;

static int is_pow2(size_t v)
{
    return v != 0 && (v & (v - 1u)) == 0;
}

size_t agni_android_alloc_align(void)
{
    return alignof(max_align_t);
}

size_t agni_android_elf_segment_align(void)
{
    return AGNI_ANDROID_ELF_SEGMENT_ALIGN;
}

size_t agni_android_page_size(void)
{
    size_t cached = __atomic_load_n(&g_cached_page_size, __ATOMIC_ACQUIRE);
    if (cached != 0)
    {
        return cached;
    }
    const long queried = sysconf(_SC_PAGESIZE);
    if (queried <= 0)
    {
        return 0;
    }
    const size_t page = (size_t)queried;
    if (!is_pow2(page))
    {
        return 0;
    }
    __atomic_store_n(&g_cached_page_size, page, __ATOMIC_RELEASE);
    return page;
}

int agni_android_round_up_to_granularity(size_t bytes, size_t granularity, size_t* out)
{
    if (out == NULL || !is_pow2(granularity))
    {
        return -EINVAL;
    }
    if (bytes == 0)
    {
        *out = granularity;
        return 0;
    }
    const size_t mask = granularity - 1u;
    if (bytes > SIZE_MAX - mask)
    {
        return -EOVERFLOW;
    }
    *out = (bytes + mask) & ~mask;
    return 0;
}

void* agni_android_aligned_alloc(size_t size, size_t align)
{
    if (size > (size_t)PTRDIFF_MAX || !is_pow2(align))
    {
        return NULL;
    }
    if (size == 0)
    {
        size = 1;
    }
    const size_t base_align = agni_android_alloc_align();
    if (align <= base_align)
    {
        return malloc(size);
    }
    if (align < sizeof(void*))
    {
        align = sizeof(void*);
    }
    void* ptr = NULL;
    if (posix_memalign(&ptr, align, size) != 0)
    {
        return NULL;
    }
    return ptr;
}

void agni_android_aligned_free(void* ptr)
{
    free(ptr);
}

void* agni_android_map_pages(size_t bytes, int prot, size_t* mapped_len_out)
{
    if (mapped_len_out == NULL)
    {
        errno = EINVAL;
        return NULL;
    }
    *mapped_len_out = 0;
    const size_t page = agni_android_page_size();
    if (page == 0)
    {
        errno = ENOSYS;
        return NULL;
    }
    size_t len = 0;
    const int rc = agni_android_round_up_to_granularity(bytes, page, &len);
    if (rc != 0)
    {
        errno = -rc;
        return NULL;
    }
    void* p = mmap(NULL, len, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
    {
        return NULL;
    }
    *mapped_len_out = len;
    return p;
}

int agni_android_protect_pages(void* addr, size_t mapped_len, int prot)
{
    const size_t page = agni_android_page_size();
    if (addr == NULL || mapped_len == 0 || page == 0)
    {
        return -EINVAL;
    }
    if (((uintptr_t)addr & (page - 1u)) != 0 || (mapped_len & (page - 1u)) != 0)
    {
        return -EINVAL;
    }
    if (mprotect(addr, mapped_len, prot) != 0)
    {
        return -errno;
    }
    return 0;
}

int agni_android_unmap_pages(void* addr, size_t mapped_len)
{
    if (addr == NULL || mapped_len == 0)
    {
        return -EINVAL;
    }
    if (munmap(addr, mapped_len) != 0)
    {
        return -errno;
    }
    return 0;
}

int agni_android_map_guarded(size_t bytes, AgniAndroidGuardedRegion* out)
{
    if (out == NULL)
    {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    const size_t page = agni_android_page_size();
    if (page == 0)
    {
        return -ENOSYS;
    }
    size_t data_len = 0;
    if (bytes > 0)
    {
        const int rc = agni_android_round_up_to_granularity(bytes, page, &data_len);
        if (rc != 0)
        {
            return rc;
        }
    }
    if (data_len > SIZE_MAX - (2u * page))
    {
        return -EOVERFLOW;
    }
    const size_t total = data_len + (2u * page);
    unsigned char* base = (unsigned char*)mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
    {
        return -errno;
    }
    unsigned char* payload = base + page;
    if (data_len > 0)
    {
        if (mprotect(payload, data_len, PROT_READ | PROT_WRITE) != 0)
        {
            const int err = errno;
            munmap(base, total);
            return -err;
        }
    }
    out->base = base;
    out->total_len = total;
    out->payload = payload;
    out->payload_len = data_len;
    out->page_size = page;
    return 0;
}

int agni_android_unmap_guarded(AgniAndroidGuardedRegion* region)
{
    if (region == NULL || region->base == NULL || region->total_len == 0)
    {
        return -EINVAL;
    }
    if (region->payload != NULL && region->payload_len > 0)
    {
        // Explicit volatile scrub before unmap so caller data is cleared on release.
        volatile unsigned char* p = (volatile unsigned char*)region->payload;
        for (size_t i = 0; i < region->payload_len; ++i)
        {
            p[i] = 0;
        }
    }
    const int rc = munmap(region->base, region->total_len);
    const int err = rc != 0 ? -errno : 0;
    memset(region, 0, sizeof(*region));
    return err;
}
