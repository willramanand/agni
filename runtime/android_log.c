// Agni Android Bionic runtime: Logcat & host diagnostic sink (A2-07).
// Bounded messages, release sensitive-payload stripping, zero terminal/stdin assumptions,
// preserves fatal panic semantics with ELF NT_GNU_BUILD_ID and image-relative frames.

#if !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "android_runtime.h"

#include <elf.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <unwind.h>

#if defined(__ANDROID__) && defined(AGNI_ANDROID_HAS_LIBLOG)
#include <android/log.h>
#endif

static pthread_mutex_t g_sink_mu = PTHREAD_MUTEX_INITIALIZER;
static AgniAndroidDiagSink g_diag_sink = NULL;
static void* g_diag_user = NULL;

void agni_android_set_diag_sink(AgniAndroidDiagSink sink, void* user)
{
    pthread_mutex_lock(&g_sink_mu);
    g_diag_sink = sink;
    g_diag_user = user;
    pthread_mutex_unlock(&g_sink_mu);
}

static size_t copy_bounded(char* dst, size_t cap, const char* src)
{
    if (cap == 0)
    {
        return 0;
    }
    if (src == NULL)
    {
        dst[0] = '\0';
        return 0;
    }
    const size_t max_chars = cap - 1u;
    size_t len = 0;
    while (len < max_chars && src[len] != '\0')
    {
        dst[len] = src[len];
        ++len;
    }
    if (src[len] != '\0' && max_chars >= 3u)
    {
        dst[max_chars - 3u] = '.';
        dst[max_chars - 2u] = '.';
        dst[max_chars - 1u] = '.';
        len = max_chars;
    }
    dst[len] = '\0';
    return len;
}

static const char* strip_path_for_release(const char* path)
{
    if (path == NULL)
    {
        return "<unknown>";
    }
#if defined(NDEBUG) && !defined(AGNI_ANDROID_DEV_DIAG)
    const char* last = path;
    for (const char* p = path; *p != '\0'; ++p)
    {
        if (*p == '/' || *p == '\\')
        {
            last = p + 1;
        }
    }
    return *last != '\0' ? last : path;
#else
    return path;
#endif
}

#if !(defined(__ANDROID__) && defined(AGNI_ANDROID_HAS_LIBLOG))
static void write_stderr_all(const char* data, size_t len)
{
    size_t off = 0;
    while (off < len)
    {
        const ssize_t n = write(STDERR_FILENO, data + off, len - off);
        if (n > 0)
        {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        break;
    }
}
#endif

int agni_android_log_write(int level, const char* tag, const char* msg)
{
    if (level < AGNI_ANDROID_LOG_DEBUG || level > AGNI_ANDROID_LOG_FATAL)
    {
        level = AGNI_ANDROID_LOG_INFO;
    }
    char safe_tag[64];
    char safe_msg[AGNI_ANDROID_LOG_MAX_BYTES];
    copy_bounded(safe_tag, sizeof(safe_tag), (tag != NULL && tag[0] != '\0') ? tag : "agni");
    const size_t msg_len = copy_bounded(safe_msg, sizeof(safe_msg), msg != NULL ? msg : "");

    AgniAndroidDiagSink sink = NULL;
    void* user = NULL;
    pthread_mutex_lock(&g_sink_mu);
    sink = g_diag_sink;
    user = g_diag_user;
    pthread_mutex_unlock(&g_sink_mu);

    if (sink != NULL)
    {
        sink(level, safe_tag, safe_msg, user);
    }

#if defined(__ANDROID__) && defined(AGNI_ANDROID_HAS_LIBLOG)
    (void)__android_log_write(level, safe_tag, safe_msg);
#else
    if (sink == NULL)
    {
        char line[AGNI_ANDROID_LOG_MAX_BYTES + 80];
        size_t pos = 0;
        const char prefix = (level == AGNI_ANDROID_LOG_FATAL)   ? 'F'
                            : (level == AGNI_ANDROID_LOG_ERROR) ? 'E'
                            : (level == AGNI_ANDROID_LOG_WARN)  ? 'W'
                            : (level == AGNI_ANDROID_LOG_DEBUG) ? 'D'
                                                                : 'I';
        line[pos++] = prefix;
        line[pos++] = '/';
        for (size_t i = 0; safe_tag[i] != '\0' && pos < sizeof(line) - 4; ++i)
        {
            line[pos++] = safe_tag[i];
        }
        line[pos++] = ':';
        line[pos++] = ' ';
        for (size_t i = 0; i < msg_len && pos < sizeof(line) - 2; ++i)
        {
            line[pos++] = safe_msg[i];
        }
        line[pos++] = '\n';
        write_stderr_all(line, pos);
    }
#endif
    return (int)msg_len;
}

int agni_android_log_sensitive(int level, const char* tag, const char* msg)
{
#if defined(NDEBUG) && !defined(AGNI_ANDROID_DEV_DIAG)
    (void)msg;
    return agni_android_log_write(level, tag, "[REDACTED]");
#else
    return agni_android_log_write(level, tag, msg);
#endif
}

typedef struct AgniBuildIdCtx
{
    uintptr_t bias;
    uintptr_t begin;
    uintptr_t end;
    const uint8_t* id;
    size_t id_len;
    uintptr_t target_pc;
} AgniBuildIdCtx;

static void scan_notes(const ElfW(Phdr) * phdr, uintptr_t bias, AgniBuildIdCtx* ctx)
{
    const uint8_t* cur = (const uint8_t*)(bias + phdr->p_vaddr);
    const uint8_t* end = cur + phdr->p_memsz;
    const size_t align = phdr->p_align >= 4 ? (size_t)phdr->p_align : 4u;
    while (cur + sizeof(ElfW(Nhdr)) <= end)
    {
        ElfW(Nhdr) nh;
        memcpy(&nh, cur, sizeof(nh));
        const size_t name_off = (sizeof(nh) + (align - 1u)) & ~(align - 1u);
        const size_t name_pad = ((size_t)nh.n_namesz + (align - 1u)) & ~(align - 1u);
        const size_t desc_pad = ((size_t)nh.n_descsz + (align - 1u)) & ~(align - 1u);
        if (name_off > (size_t)(end - cur) || name_pad > (size_t)(end - cur) - name_off ||
            desc_pad > (size_t)(end - cur) - name_off - name_pad)
        {
            break;
        }
        const char* name = (const char*)(cur + name_off);
        const uint8_t* desc = cur + name_off + name_pad;
        if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4 && memcmp(name, "GNU", 4) == 0)
        {
            ctx->id = desc;
            ctx->id_len = (size_t)nh.n_descsz;
            return;
        }
        cur += name_off + name_pad + desc_pad;
    }
}

static int find_image_cb(struct dl_phdr_info* info, size_t size, void* data)
{
    (void)size;
    AgniBuildIdCtx* ctx = (AgniBuildIdCtx*)data;
    int hit = 0;
    uintptr_t begin = UINTPTR_MAX;
    uintptr_t end = 0;
    for (int i = 0; i < info->dlpi_phnum; ++i)
    {
        const ElfW(Phdr)* p = &info->dlpi_phdr[i];
        if (p->p_type == PT_LOAD)
        {
            const uintptr_t b = info->dlpi_addr + p->p_vaddr;
            const uintptr_t e = b + p->p_memsz;
            if (b < begin)
            {
                begin = b;
            }
            if (e > end)
            {
                end = e;
            }
            if (ctx->target_pc >= b && ctx->target_pc < e)
            {
                hit = 1;
            }
        }
    }
    if (!hit)
    {
        return 0;
    }
    ctx->bias = info->dlpi_addr;
    ctx->begin = begin;
    ctx->end = end;
    for (int i = 0; i < info->dlpi_phnum; ++i)
    {
        if (info->dlpi_phdr[i].p_type == PT_NOTE)
        {
            scan_notes(&info->dlpi_phdr[i], info->dlpi_addr, ctx);
            if (ctx->id != NULL)
            {
                break;
            }
        }
    }
    return 1;
}

size_t agni_android_build_id(uint8_t* out, size_t cap)
{
    AgniBuildIdCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.target_pc = (uintptr_t)&agni_android_build_id;
    dl_iterate_phdr(find_image_cb, &ctx);
    if (ctx.id == NULL || ctx.id_len == 0)
    {
        return 0;
    }
    const size_t n = ctx.id_len < cap ? ctx.id_len : cap;
    if (out != NULL && n > 0)
    {
        memcpy(out, ctx.id, n);
    }
    return ctx.id_len;
}

static size_t append_str(char* dst, size_t cap, size_t pos, const char* s)
{
    if (s == NULL)
    {
        return pos;
    }
    while (*s != '\0' && pos + 1u < cap)
    {
        dst[pos++] = *s++;
    }
    dst[pos] = '\0';
    return pos;
}

static size_t append_u64_dec(char* dst, size_t cap, size_t pos, uint64_t v)
{
    char tmp[24];
    size_t n = 0;
    if (v == 0)
    {
        tmp[n++] = '0';
    }
    else
    {
        while (v > 0 && n < sizeof(tmp))
        {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0 && pos + 1u < cap)
    {
        dst[pos++] = tmp[--n];
    }
    dst[pos] = '\0';
    return pos;
}

static size_t append_hex_u64(char* dst, size_t cap, size_t pos, uint64_t v)
{
    static const char hex[] = "0123456789abcdef";
    char tmp[16];
    size_t n = 0;
    if (v == 0)
    {
        tmp[n++] = '0';
    }
    else
    {
        while (v > 0 && n < sizeof(tmp))
        {
            tmp[n++] = hex[v & 0xFu];
            v >>= 4u;
        }
    }
    while (n > 0 && pos + 1u < cap)
    {
        dst[pos++] = tmp[--n];
    }
    dst[pos] = '\0';
    return pos;
}

static size_t append_hex_bytes(char* dst, size_t cap, size_t pos, const uint8_t* bytes, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len && pos + 2u < cap; ++i)
    {
        dst[pos++] = hex[(bytes[i] >> 4u) & 0xFu];
        dst[pos++] = hex[bytes[i] & 0xFu];
    }
    dst[pos] = '\0';
    return pos;
}

typedef struct AgniTraceWalk
{
    const AgniBuildIdCtx* image;
    unsigned skip;
    unsigned printed;
} AgniTraceWalk;

static _Unwind_Reason_Code trace_cb(struct _Unwind_Context* uc, void* arg)
{
    AgniTraceWalk* w = (AgniTraceWalk*)arg;
    const uintptr_t pc = _Unwind_GetIP(uc);
    if (w->skip > 0)
    {
        w->skip -= 1u;
        return _URC_NO_REASON;
    }
    if (w->printed >= AGNI_ANDROID_TRACE_MAX_FRAMES)
    {
        return _URC_END_OF_STACK;
    }
    if (pc >= w->image->begin && pc < w->image->end)
    {
        char line[96];
        size_t pos = 0;
        pos = append_str(line, sizeof(line), pos, "agni-frame ");
        pos = append_u64_dec(line, sizeof(line), pos, w->printed++);
        pos = append_str(line, sizeof(line), pos, " 0x");
        pos = append_hex_u64(line, sizeof(line), pos, (uint64_t)(pc - w->image->bias));
        (void)agni_android_log_write(AGNI_ANDROID_LOG_FATAL, "agni-panic", line);
    }
    return _URC_NO_REASON;
}

void agni_android_log_panic_bridge(const char* category, const char* file, uint64_t line, uint64_t col)
{
    char buf[AGNI_ANDROID_LOG_MAX_BYTES];
    size_t pos = 0;
    pos = append_str(buf, sizeof(buf), pos, "agni-panic: ");
    pos = append_str(buf, sizeof(buf), pos, category != NULL ? category : "panic");
    pos = append_str(buf, sizeof(buf), pos, " at ");
    pos = append_str(buf, sizeof(buf), pos, strip_path_for_release(file));
    pos = append_str(buf, sizeof(buf), pos, ":");
    pos = append_u64_dec(buf, sizeof(buf), pos, line);
    pos = append_str(buf, sizeof(buf), pos, ":");
    pos = append_u64_dec(buf, sizeof(buf), pos, col);
    (void)agni_android_log_write(AGNI_ANDROID_LOG_FATAL, "agni-panic", buf);

    AgniBuildIdCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.target_pc = (uintptr_t)&agni_android_log_panic_bridge;
    dl_iterate_phdr(find_image_cb, &ctx);

    pos = 0;
    pos = append_str(buf, sizeof(buf), pos, "agni-trace build-id=");
    if (ctx.id != NULL && ctx.id_len > 0)
    {
        pos = append_hex_bytes(buf, sizeof(buf), pos, ctx.id, ctx.id_len);
    }
    (void)agni_android_log_write(AGNI_ANDROID_LOG_FATAL, "agni-panic", buf);

    if (ctx.end > ctx.begin)
    {
        AgniTraceWalk walk = {&ctx, 1u, 0u};
        _Unwind_Backtrace(trace_cb, &walk);
    }
}
