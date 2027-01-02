// Agni Android Bionic runtime: panic hook bridge & explicit unsupported desktop helpers.
// Avoids modifying runtime/panic.c, runtime/args.c, or runtime/crash.c.

#include "android_runtime.h"

#include <errno.h>
#include <stdlib.h>

// Matches AgniPanicInfo / AgniStr layout in runtime/panic.c.
typedef struct AgniPanicBridgeStr
{
    const char* ptr;
    size_t len;
} AgniPanicBridgeStr;

typedef struct AgniPanicBridgeInfo
{
    AgniPanicBridgeStr message;
    AgniPanicBridgeStr file;
    AgniPanicBridgeStr thread;
    uint64_t line;
    uint64_t column;
    uint64_t thread_id;
} AgniPanicBridgeInfo;

typedef void (*AgniPanicBridgeHook)(const AgniPanicBridgeInfo* info);
extern void agni_rt_set_panic_hook(AgniPanicBridgeHook hook) __attribute__((weak));

static void android_panic_hook_impl(const AgniPanicBridgeInfo* info)
{
    const char* msg = (info != NULL && info->message.ptr != NULL) ? info->message.ptr : "panic";
    const char* file = (info != NULL && info->file.ptr != NULL) ? info->file.ptr : "<unknown>";
    const uint64_t line = info != NULL ? info->line : 0u;
    const uint64_t col = info != NULL ? info->column : 0u;
    agni_android_log_panic_bridge(msg, file, line, col);
    abort();
}

void agni_android_install_panic_hook(void)
{
    if (agni_rt_set_panic_hook != NULL)
    {
        agni_rt_set_panic_hook(android_panic_hook_impl);
    }
}

int agni_android_desktop_spawn_unsupported(void)
{
    return -ENOSYS;
}

// `agni_rt_*` forwarders matching the compiler's E0611 stdlib runtime allowlist.
size_t agni_rt_android_page_size(void)
{
    return agni_android_page_size();
}
size_t agni_rt_android_alloc_align(void)
{
    return agni_android_alloc_align();
}
size_t agni_rt_android_elf_segment_align(void)
{
    return agni_android_elf_segment_align();
}
uint32_t agni_rt_android_online_cpus(void)
{
    return agni_android_online_cpus();
}
uint64_t agni_rt_android_thread_id(void)
{
    return agni_android_thread_id();
}
int agni_rt_android_is_main_thread(void)
{
    return agni_android_is_main_thread();
}
int agni_rt_android_log_write(int level, const char* tag, const char* msg)
{
    return agni_android_log_write(level, tag, msg);
}
int agni_rt_android_log_sensitive(int level, const char* tag, const char* msg)
{
    return agni_android_log_sensitive(level, tag, msg);
}
int agni_rt_android_desktop_spawn_unsupported(void)
{
    return agni_android_desktop_spawn_unsupported();
}
