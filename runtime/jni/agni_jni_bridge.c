// Agni Android JNI runtime bridge support library implementation (C11).

#include "agni_jni_bridge.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef SRWLOCK AgniMutex;
#define AGNI_MUTEX_INIT SRWLOCK_INIT
static inline void agni_mutex_init(AgniMutex* m)
{
    InitializeSRWLock(m);
}
static inline void agni_mutex_destroy(AgniMutex* m)
{
    (void)m;
}
static inline void agni_mutex_lock(AgniMutex* m)
{
    AcquireSRWLockExclusive(m);
}
static inline void agni_mutex_unlock(AgniMutex* m)
{
    ReleaseSRWLockExclusive(m);
}

uint64_t agni_jni_current_thread_id(void)
{
    return (uint64_t)GetCurrentThreadId();
}
#else
#include <pthread.h>
#include <stdint.h>

typedef pthread_mutex_t AgniMutex;
#define AGNI_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
static inline void agni_mutex_init(AgniMutex* m)
{
    (void)pthread_mutex_init(m, NULL);
}
static inline void agni_mutex_destroy(AgniMutex* m)
{
    (void)pthread_mutex_destroy(m);
}
static inline void agni_mutex_lock(AgniMutex* m)
{
    (void)pthread_mutex_lock(m);
}
static inline void agni_mutex_unlock(AgniMutex* m)
{
    (void)pthread_mutex_unlock(m);
}

uint64_t agni_jni_current_thread_id(void)
{
    return (uint64_t)(uintptr_t)pthread_self();
}
#endif

// ---------------------------------------------------------------------------
// Status strings & Java exception mapping
// ---------------------------------------------------------------------------

const char* agni_jni_status_name(AgniJniStatus status)
{
    switch (status)
    {
    case AGNI_JNI_OK:
        return "ok";
    case AGNI_JNI_ERR_INVALID_ARGUMENT:
        return "invalid_argument";
    case AGNI_JNI_ERR_OVERFLOW:
        return "overflow";
    case AGNI_JNI_ERR_CLOSED_SESSION:
        return "closed_session";
    case AGNI_JNI_ERR_UNSUPPORTED_FEATURE:
        return "unsupported_feature";
    case AGNI_JNI_ERR_PERMISSION_DENIED:
        return "permission_denied";
    case AGNI_JNI_ERR_CANCELLED:
        return "cancelled";
    case AGNI_JNI_ERR_UNAVAILABLE:
        return "unavailable";
    case AGNI_JNI_ERR_OOM:
        return "oom";
    case AGNI_JNI_ERR_BUSY:
        return "busy";
    case AGNI_JNI_ERR_STALE_TOKEN:
        return "stale_token";
    case AGNI_JNI_ERR_WRONG_SESSION:
        return "wrong_session";
    case AGNI_JNI_ERR_PENDING_EXCEPTION:
        return "pending_exception";
    case AGNI_JNI_ERR_INVALID_UTF:
        return "invalid_utf";
    case AGNI_JNI_ERR_ALIGNMENT:
        return "alignment";
    case AGNI_JNI_ERR_THREAD_AFFINITY:
        return "thread_affinity";
    case AGNI_JNI_ERR_INTERNAL_FAULT:
        return "internal_fault";
    default:
        return "unknown";
    }
}

const char* agni_jni_status_exception_class(AgniJniStatus status)
{
    switch (status)
    {
    case AGNI_JNI_ERR_INVALID_ARGUMENT:
    case AGNI_JNI_ERR_INVALID_UTF:
    case AGNI_JNI_ERR_ALIGNMENT:
    case AGNI_JNI_ERR_WRONG_SESSION:
        return "java/lang/IllegalArgumentException";
    case AGNI_JNI_ERR_OVERFLOW:
        return "java/lang/ArithmeticException";
    case AGNI_JNI_ERR_CLOSED_SESSION:
    case AGNI_JNI_ERR_STALE_TOKEN:
    case AGNI_JNI_ERR_BUSY:
    case AGNI_JNI_ERR_THREAD_AFFINITY:
        return "java/lang/IllegalStateException";
    case AGNI_JNI_ERR_UNSUPPORTED_FEATURE:
        return "java/lang/UnsupportedOperationException";
    case AGNI_JNI_ERR_PERMISSION_DENIED:
        return "java/lang/SecurityException";
    case AGNI_JNI_ERR_CANCELLED:
        return "java/util/concurrent/CancellationException";
    case AGNI_JNI_ERR_OOM:
        return "java/lang/OutOfMemoryError";
    default:
        return "java/lang/RuntimeException";
    }
}

void agni_jni_free(void* ptr)
{
    free(ptr);
}

// ---------------------------------------------------------------------------
// 1. Exact-width scalar conversions & checked arithmetic
// ---------------------------------------------------------------------------

AgniJniStatus agni_jni_jint_to_i8(jint value, int8_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value < INT8_MIN || value > INT8_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (int8_t)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_jint_to_u8(jint value, uint8_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value < 0 || value > UINT8_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (uint8_t)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_jint_to_i16(jint value, int16_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value < INT16_MIN || value > INT16_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (int16_t)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_jint_to_u16(jint value, uint16_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value < 0 || value > UINT16_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (uint16_t)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_jint_to_u32(jint value, uint32_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value < 0)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (uint32_t)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_u32_to_jint(uint32_t value, jint* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value > (uint32_t)INT32_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (jint)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_jlong_to_u64(jlong value, uint64_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value < 0)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (uint64_t)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_u64_to_jlong(uint64_t value, jlong* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value > (uint64_t)INT64_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (jlong)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_jlong_to_size(jlong value, size_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value < 0)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    const uint64_t uval = (uint64_t)value;
    if (uval > (uint64_t)SIZE_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (size_t)uval;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_size_to_jint(size_t value, jint* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (value > (size_t)INT32_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (jint)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_size_to_jlong(size_t value, jlong* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if ((uint64_t)value > (uint64_t)INT64_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = (jlong)value;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_checked_add_i64(int64_t a, int64_t b, int64_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b))
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = a + b;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_checked_mul_i64(int64_t a, int64_t b, int64_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (a == 0 || b == 0)
    {
        *out = 0;
        return AGNI_JNI_OK;
    }
    if (a > 0)
    {
        if (b > 0)
        {
            if (a > INT64_MAX / b)
            {
                return AGNI_JNI_ERR_OVERFLOW;
            }
        }
        else
        {
            if (b < INT64_MIN / a)
            {
                return AGNI_JNI_ERR_OVERFLOW;
            }
        }
    }
    else
    {
        if (b > 0)
        {
            if (a < INT64_MIN / b)
            {
                return AGNI_JNI_ERR_OVERFLOW;
            }
        }
        else
        {
            if (a < INT64_MAX / b)
            {
                return AGNI_JNI_ERR_OVERFLOW;
            }
        }
    }
    *out = a * b;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_checked_add_size(size_t a, size_t b, size_t* out)
{
    if (!out)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (b > SIZE_MAX - a)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out = a + b;
    return AGNI_JNI_OK;
}

// ---------------------------------------------------------------------------
// 2. Strict UTF-16 <-> validated UTF-8 + IME WTF-8 transitional mode
// ---------------------------------------------------------------------------

static inline bool is_high_surrogate(uint16_t u)
{
    return u >= 0xD800u && u <= 0xDBFFu;
}

static inline bool is_low_surrogate(uint16_t u)
{
    return u >= 0xDC00u && u <= 0xDFFFu;
}

static AgniJniStatus utf16_to_utf8_impl(const uint16_t* src, size_t src_len, uint8_t* out_utf8, size_t out_cap,
                                        size_t* out_len, bool allow_ime_wtf8)
{
    if (!out_len)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (src_len > 0 && !src)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (out_cap > 0 && !out_utf8)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }

    size_t needed = 0;
    size_t i = 0;
    while (i < src_len)
    {
        uint32_t cp = src[i++];
        if (is_high_surrogate((uint16_t)cp))
        {
            if (i < src_len && is_low_surrogate(src[i]))
            {
                const uint32_t low = src[i++];
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
            }
            else if (!allow_ime_wtf8)
            {
                return AGNI_JNI_ERR_INVALID_UTF;
            }
        }
        else if (is_low_surrogate((uint16_t)cp))
        {
            if (!allow_ime_wtf8)
            {
                return AGNI_JNI_ERR_INVALID_UTF;
            }
        }

        size_t enc_len = 0;
        if (cp <= 0x7Fu)
        {
            enc_len = 1;
        }
        else if (cp <= 0x7FFu)
        {
            enc_len = 2;
        }
        else if (cp <= 0xFFFFu)
        {
            enc_len = 3;
        }
        else
        {
            enc_len = 4;
        }

        if (needed > SIZE_MAX - enc_len)
        {
            return AGNI_JNI_ERR_OVERFLOW;
        }
        if (out_utf8 && needed + enc_len <= out_cap)
        {
            if (enc_len == 1)
            {
                out_utf8[needed] = (uint8_t)cp;
            }
            else if (enc_len == 2)
            {
                out_utf8[needed] = (uint8_t)(0xC0u | (cp >> 6));
                out_utf8[needed + 1] = (uint8_t)(0x80u | (cp & 0x3Fu));
            }
            else if (enc_len == 3)
            {
                out_utf8[needed] = (uint8_t)(0xE0u | (cp >> 12));
                out_utf8[needed + 1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
                out_utf8[needed + 2] = (uint8_t)(0x80u | (cp & 0x3Fu));
            }
            else
            {
                out_utf8[needed] = (uint8_t)(0xF0u | (cp >> 18));
                out_utf8[needed + 1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
                out_utf8[needed + 2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
                out_utf8[needed + 3] = (uint8_t)(0x80u | (cp & 0x3Fu));
            }
        }
        needed += enc_len;
    }

    *out_len = needed;
    if (out_utf8 && needed > out_cap)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    if (!out_utf8 && needed > 0)
    {
        return AGNI_JNI_OK;
    }
    return AGNI_JNI_OK;
}

static AgniJniStatus utf8_to_utf16_impl(const uint8_t* src, size_t src_len, uint16_t* out_utf16, size_t out_cap,
                                        size_t* out_len, bool allow_ime_wtf8)
{
    if (!out_len)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (src_len > 0 && !src)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (out_cap > 0 && !out_utf16)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }

    size_t needed = 0;
    size_t i = 0;
    bool prev_was_wtf8_high = false;
    while (i < src_len)
    {
        const uint8_t b0 = src[i];
        uint32_t cp = 0;
        size_t adv = 0;
        bool is_surrogate_cp = false;

        if (b0 <= 0x7Fu)
        {
            cp = b0;
            adv = 1;
        }
        else if (b0 >= 0xC2u && b0 <= 0xDFu)
        {
            if (i + 1 >= src_len)
            {
                return AGNI_JNI_ERR_INVALID_UTF;
            }
            const uint8_t b1 = src[i + 1];
            if ((b1 & 0xC0u) != 0x80u)
            {
                return AGNI_JNI_ERR_INVALID_UTF;
            }
            cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
            adv = 2;
        }
        else if (b0 >= 0xE0u && b0 <= 0xEFu)
        {
            if (i + 2 >= src_len)
            {
                return AGNI_JNI_ERR_INVALID_UTF;
            }
            const uint8_t b1 = src[i + 1];
            const uint8_t b2 = src[i + 2];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u)
            {
                return AGNI_JNI_ERR_INVALID_UTF;
            }
            if (b0 == 0xE0u && b1 < 0xA0u)
            {
                return AGNI_JNI_ERR_INVALID_UTF; // overlong
            }
            cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(b1 & 0x3Fu) << 6) | (uint32_t)(b2 & 0x3Fu);
            if (cp >= 0xD800u && cp <= 0xDFFFu)
            {
                if (!allow_ime_wtf8)
                {
                    return AGNI_JNI_ERR_INVALID_UTF;
                }
                // WTF-8 forbids an encoded high surrogate immediately followed by a low surrogate.
                if (prev_was_wtf8_high && cp >= 0xDC00u && cp <= 0xDFFFu)
                {
                    return AGNI_JNI_ERR_INVALID_UTF;
                }
                is_surrogate_cp = true;
            }
            adv = 3;
        }
        else if (b0 >= 0xF0u && b0 <= 0xF4u)
        {
            if (i + 3 >= src_len)
            {
                return AGNI_JNI_ERR_INVALID_UTF;
            }
            const uint8_t b1 = src[i + 1];
            const uint8_t b2 = src[i + 2];
            const uint8_t b3 = src[i + 3];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u)
            {
                return AGNI_JNI_ERR_INVALID_UTF;
            }
            if (b0 == 0xF0u && b1 < 0x90u)
            {
                return AGNI_JNI_ERR_INVALID_UTF; // overlong
            }
            if (b0 == 0xF4u && b1 > 0x8Fu)
            {
                return AGNI_JNI_ERR_INVALID_UTF; // > U+10FFFF
            }
            cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(b1 & 0x3Fu) << 12) | ((uint32_t)(b2 & 0x3Fu) << 6) |
                 (uint32_t)(b3 & 0x3Fu);
            adv = 4;
        }
        else
        {
            return AGNI_JNI_ERR_INVALID_UTF;
        }

        prev_was_wtf8_high = is_surrogate_cp && (cp >= 0xD800u && cp <= 0xDBFFu);
        i += adv;

        const size_t units = (cp <= 0xFFFFu) ? 1u : 2u;
        if (needed > SIZE_MAX - units)
        {
            return AGNI_JNI_ERR_OVERFLOW;
        }
        if (out_utf16 && needed + units <= out_cap)
        {
            if (units == 1u)
            {
                out_utf16[needed] = (uint16_t)cp;
            }
            else
            {
                const uint32_t adj = cp - 0x10000u;
                out_utf16[needed] = (uint16_t)(0xD800u + (adj >> 10));
                out_utf16[needed + 1] = (uint16_t)(0xDC00u + (adj & 0x3FFu));
            }
        }
        needed += units;
    }

    *out_len = needed;
    if (out_utf16 && needed > out_cap)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_utf16_to_utf8_strict(const uint16_t* src, size_t src_len, uint8_t* out_utf8, size_t out_cap,
                                            size_t* out_len)
{
    return utf16_to_utf8_impl(src, src_len, out_utf8, out_cap, out_len, false);
}

AgniJniStatus agni_jni_utf8_to_utf16_strict(const uint8_t* src, size_t src_len, uint16_t* out_utf16, size_t out_cap,
                                            size_t* out_len)
{
    return utf8_to_utf16_impl(src, src_len, out_utf16, out_cap, out_len, false);
}

AgniJniStatus agni_jni_utf16_to_utf8_ime(const uint16_t* src, size_t src_len, uint8_t* out_utf8, size_t out_cap,
                                         size_t* out_len)
{
    return utf16_to_utf8_impl(src, src_len, out_utf8, out_cap, out_len, true);
}

AgniJniStatus agni_jni_utf8_to_utf16_ime(const uint8_t* src, size_t src_len, uint16_t* out_utf16, size_t out_cap,
                                         size_t* out_len)
{
    return utf8_to_utf16_impl(src, src_len, out_utf16, out_cap, out_len, true);
}

static AgniJniStatus jstring_to_utf8_impl(JNIEnv* env, jstring str, size_t max_utf8_bytes, uint8_t** out_utf8,
                                          size_t* out_len, bool allow_ime_wtf8)
{
    if (!env || !str || !out_utf8 || !out_len)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    *out_utf8 = NULL;
    *out_len = 0;

    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }

    const jsize utf16_jsize = (*env)->GetStringLength(env, str);
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (utf16_jsize < 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    const size_t utf16_len = (size_t)utf16_jsize;
    if (utf16_len == 0)
    {
        uint8_t* empty = (uint8_t*)malloc(1);
        if (!empty)
        {
            return AGNI_JNI_ERR_OOM;
        }
        empty[0] = 0;
        *out_utf8 = empty;
        *out_len = 0;
        return AGNI_JNI_OK;
    }

    if (utf16_len > max_utf8_bytes)
    {
        // Each UTF-16 code unit produces at least 1 UTF-8 byte (surrogate pairs: 2 units -> 4 bytes >= 2).
        return AGNI_JNI_ERR_OVERFLOW;
    }
    if (utf16_len > SIZE_MAX / sizeof(jchar))
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }

    jchar stack_buf[128];
    jchar* utf16_buf = stack_buf;
    if (utf16_len > 128)
    {
        utf16_buf = (jchar*)malloc(utf16_len * sizeof(jchar));
        if (!utf16_buf)
        {
            return AGNI_JNI_ERR_OOM;
        }
    }

    (*env)->GetStringRegion(env, str, 0, utf16_jsize, utf16_buf);
    if (agni_jni_has_pending_exception(env))
    {
        if (utf16_buf != stack_buf)
        {
            free(utf16_buf);
        }
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }

    size_t required = 0;
    AgniJniStatus st = utf16_to_utf8_impl((const uint16_t*)utf16_buf, utf16_len, NULL, 0, &required, allow_ime_wtf8);
    if (st != AGNI_JNI_OK)
    {
        if (utf16_buf != stack_buf)
        {
            free(utf16_buf);
        }
        return st;
    }
    if (required > max_utf8_bytes || required == SIZE_MAX)
    {
        if (utf16_buf != stack_buf)
        {
            free(utf16_buf);
        }
        return AGNI_JNI_ERR_OVERFLOW;
    }

    uint8_t* utf8_buf = (uint8_t*)malloc(required + 1);
    if (!utf8_buf)
    {
        if (utf16_buf != stack_buf)
        {
            free(utf16_buf);
        }
        return AGNI_JNI_ERR_OOM;
    }

    size_t written = 0;
    st = utf16_to_utf8_impl((const uint16_t*)utf16_buf, utf16_len, utf8_buf, required, &written, allow_ime_wtf8);
    if (utf16_buf != stack_buf)
    {
        free(utf16_buf);
    }
    if (st != AGNI_JNI_OK)
    {
        free(utf8_buf);
        return st;
    }
    utf8_buf[written] = 0;
    *out_utf8 = utf8_buf;
    *out_len = written;
    return AGNI_JNI_OK;
}

static AgniJniStatus utf8_to_jstring_impl(JNIEnv* env, const uint8_t* utf8, size_t utf8_len, jstring* out_str,
                                          bool allow_ime_wtf8)
{
    if (!env || !out_str)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (utf8_len > 0 && !utf8)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    *out_str = NULL;

    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }

    if (utf8_len == 0)
    {
        const jchar empty = 0;
        jstring s = (*env)->NewString(env, &empty, 0);
        if (agni_jni_has_pending_exception(env))
        {
            if (s)
            {
                (*env)->DeleteLocalRef(env, s);
            }
            return AGNI_JNI_ERR_PENDING_EXCEPTION;
        }
        if (!s)
        {
            return AGNI_JNI_ERR_OOM;
        }
        *out_str = s;
        return AGNI_JNI_OK;
    }

    size_t utf16_needed = 0;
    AgniJniStatus st = utf8_to_utf16_impl(utf8, utf8_len, NULL, 0, &utf16_needed, allow_ime_wtf8);
    if (st != AGNI_JNI_OK)
    {
        return st;
    }
    if (utf16_needed > (size_t)INT32_MAX || utf16_needed > SIZE_MAX / sizeof(jchar))
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }

    jchar stack_buf[128];
    jchar* utf16_buf = stack_buf;
    if (utf16_needed > 128)
    {
        utf16_buf = (jchar*)malloc(utf16_needed * sizeof(jchar));
        if (!utf16_buf)
        {
            return AGNI_JNI_ERR_OOM;
        }
    }

    size_t written = 0;
    st = utf8_to_utf16_impl(utf8, utf8_len, (uint16_t*)utf16_buf, utf16_needed, &written, allow_ime_wtf8);
    if (st != AGNI_JNI_OK)
    {
        if (utf16_buf != stack_buf)
        {
            free(utf16_buf);
        }
        return st;
    }

    jstring s = (*env)->NewString(env, utf16_buf, (jsize)written);
    if (utf16_buf != stack_buf)
    {
        free(utf16_buf);
    }
    if (agni_jni_has_pending_exception(env))
    {
        if (s)
        {
            (*env)->DeleteLocalRef(env, s);
        }
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (!s)
    {
        return AGNI_JNI_ERR_OOM;
    }
    *out_str = s;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_string_to_utf8_strict(JNIEnv* env, jstring str, size_t max_utf8_bytes, uint8_t** out_utf8,
                                             size_t* out_len)
{
    return jstring_to_utf8_impl(env, str, max_utf8_bytes, out_utf8, out_len, false);
}

AgniJniStatus agni_jni_utf8_to_string_strict(JNIEnv* env, const uint8_t* utf8, size_t utf8_len, jstring* out_str)
{
    return utf8_to_jstring_impl(env, utf8, utf8_len, out_str, false);
}

AgniJniStatus agni_jni_string_to_utf8_ime(JNIEnv* env, jstring str, size_t max_utf8_bytes, uint8_t** out_utf8,
                                          size_t* out_len)
{
    return jstring_to_utf8_impl(env, str, max_utf8_bytes, out_utf8, out_len, true);
}

AgniJniStatus agni_jni_utf8_to_string_ime(JNIEnv* env, const uint8_t* utf8, size_t utf8_len, jstring* out_str)
{
    return utf8_to_jstring_impl(env, utf8, utf8_len, out_str, true);
}

// ---------------------------------------------------------------------------
// 3. Byte array region operations & bounded copies (zero pinning)
// ---------------------------------------------------------------------------

AgniJniStatus agni_jni_read_byte_array(JNIEnv* env, jbyteArray array, size_t offset, size_t length, size_t max_bytes,
                                       uint8_t* out_buf)
{
    if (!env || !array)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (length > 0 && !out_buf)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (length > max_bytes)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }

    const jsize arr_jsize = (*env)->GetArrayLength(env, array);
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (arr_jsize < 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    const size_t arr_len = (size_t)arr_jsize;
    if (offset > arr_len || length > arr_len - offset)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    if (length == 0)
    {
        return AGNI_JNI_OK;
    }

    (*env)->GetByteArrayRegion(env, array, (jsize)offset, (jsize)length, (jbyte*)out_buf);
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_read_byte_array_alloc(JNIEnv* env, jbyteArray array, size_t max_bytes, uint8_t** out_buf,
                                             size_t* out_len)
{
    if (!env || !array || !out_buf || !out_len)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    *out_buf = NULL;
    *out_len = 0;

    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }

    const jsize arr_jsize = (*env)->GetArrayLength(env, array);
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (arr_jsize < 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    const size_t arr_len = (size_t)arr_jsize;
    if (arr_len > max_bytes)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    if (arr_len == 0)
    {
        *out_buf = NULL;
        *out_len = 0;
        return AGNI_JNI_OK;
    }

    uint8_t* buf = (uint8_t*)malloc(arr_len);
    if (!buf)
    {
        return AGNI_JNI_ERR_OOM;
    }
    (*env)->GetByteArrayRegion(env, array, 0, arr_jsize, (jbyte*)buf);
    if (agni_jni_has_pending_exception(env))
    {
        free(buf);
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    *out_buf = buf;
    *out_len = arr_len;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_write_byte_array(JNIEnv* env, jbyteArray array, size_t offset, const uint8_t* src, size_t length,
                                        size_t max_bytes)
{
    if (!env || !array)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (length > 0 && !src)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (length > max_bytes)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }

    const jsize arr_jsize = (*env)->GetArrayLength(env, array);
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (arr_jsize < 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    const size_t arr_len = (size_t)arr_jsize;
    if (offset > arr_len || length > arr_len - offset)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    if (length == 0)
    {
        return AGNI_JNI_OK;
    }

    (*env)->SetByteArrayRegion(env, array, (jsize)offset, (jsize)length, (const jbyte*)src);
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_new_byte_array_copy(JNIEnv* env, const uint8_t* src, size_t length, size_t max_bytes,
                                           jbyteArray* out_array)
{
    if (!env || !out_array)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (length > 0 && !src)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (length > max_bytes || length > (size_t)INT32_MAX)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    *out_array = NULL;

    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }

    jbyteArray arr = (*env)->NewByteArray(env, (jsize)length);
    if (agni_jni_has_pending_exception(env))
    {
        if (arr)
        {
            (*env)->DeleteLocalRef(env, arr);
        }
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (!arr)
    {
        return AGNI_JNI_ERR_OOM;
    }

    if (length > 0)
    {
        (*env)->SetByteArrayRegion(env, arr, 0, (jsize)length, (const jbyte*)src);
        if (agni_jni_has_pending_exception(env))
        {
            (*env)->DeleteLocalRef(env, arr);
            return AGNI_JNI_ERR_PENDING_EXCEPTION;
        }
    }

    *out_array = arr;
    return AGNI_JNI_OK;
}

// ---------------------------------------------------------------------------
// 4. Direct ByteBuffer validation
// ---------------------------------------------------------------------------

static AgniJniEndian host_endian(void)
{
    const uint16_t probe = 0x0001u;
    const uint8_t* bytes = (const uint8_t*)&probe;
    return bytes[0] == 1u ? AGNI_JNI_ENDIAN_LITTLE : AGNI_JNI_ENDIAN_BIG;
}

static AgniJniEndian resolve_endian(AgniJniEndian e)
{
    return (e == AGNI_JNI_ENDIAN_NATIVE) ? host_endian() : e;
}

AgniJniStatus agni_jni_validate_direct_buffer(JNIEnv* env, jobject buffer, const AgniJniDirectBufferSpec* spec,
                                              AgniJniDirectBufferView* out_view)
{
    if (!env || !buffer || !spec || !out_view)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    memset(out_view, 0, sizeof(*out_view));

    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (spec->require_writable && spec->is_read_only)
    {
        return AGNI_JNI_ERR_PERMISSION_DENIED;
    }
    if (spec->required_endian != AGNI_JNI_ENDIAN_ANY)
    {
        const AgniJniEndian req = resolve_endian(spec->required_endian);
        const AgniJniEndian actual = resolve_endian(spec->buffer_endian);
        if (req != actual)
        {
            return AGNI_JNI_ERR_INVALID_ARGUMENT;
        }
    }
    if (spec->required_alignment != 0 && (spec->required_alignment & (spec->required_alignment - 1u)) != 0)
    {
        return AGNI_JNI_ERR_ALIGNMENT;
    }

    void* addr = (*env)->GetDirectBufferAddress(env, buffer);
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    const jlong cap_jlong = (*env)->GetDirectBufferCapacity(env, buffer);
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (!addr || cap_jlong < 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }

    const size_t cap = (size_t)cap_jlong;
    if (spec->position > spec->limit || spec->limit > cap)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    const size_t remaining = spec->limit - spec->position;
    if (spec->offset > remaining || spec->length > remaining - spec->offset)
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }

    const size_t byte_offset = spec->position + spec->offset;
    uint8_t* ptr = (uint8_t*)addr + byte_offset;
    if (spec->required_alignment != 0 && ((uintptr_t)ptr % spec->required_alignment) != 0)
    {
        return AGNI_JNI_ERR_ALIGNMENT;
    }

    out_view->data = ptr;
    out_view->length = spec->length;
    out_view->capacity = cap;
    out_view->synchronous_only = true;
    return AGNI_JNI_OK;
}

void agni_jni_direct_buffer_release_view(AgniJniDirectBufferView* view)
{
    if (view)
    {
        memset(view, 0, sizeof(*view));
    }
}

// ---------------------------------------------------------------------------
// 5. Opaque generation-tagged session IDs
// ---------------------------------------------------------------------------

typedef enum SessionSlotState
{
    SLOT_EMPTY = 0,
    SLOT_ACTIVE = 1,
    SLOT_CLOSING = 2,
    SLOT_TOMBSTONED = 3
} SessionSlotState;

typedef struct SessionSlot
{
    SessionSlotState state;
    uint8_t kind;
    uint32_t generation;
    uint32_t active_borrows;
    void* payload;
    AgniJniSessionDestroyFn destroy_fn;
} SessionSlot;

struct AgniJniSessionTable
{
    AgniMutex lock;
    uint32_t capacity;
    uint32_t live_count;
    uint64_t nonce;
    SessionSlot* slots;
};

static uint64_t splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static uint8_t compute_session_tag(uint64_t nonce, uint8_t kind, uint32_t slot, uint32_t gen)
{
    const uint64_t packed = ((uint64_t)slot) | ((uint64_t)gen << 20) | ((uint64_t)kind << 48);
    const uint64_t h = splitmix64(packed ^ nonce);
    uint8_t tag = (uint8_t)(h ^ (h >> 8) ^ (h >> 32));
    return tag == 0 ? 0xA5u : tag;
}

static jlong encode_session_token(uint64_t nonce, uint8_t kind, uint32_t slot, uint32_t gen)
{
    const uint8_t tag = compute_session_tag(nonce, kind, slot, gen);
    const uint64_t token = ((uint64_t)(slot & 0xFFFFFu)) | ((uint64_t)(gen & 0x0FFFFFFFu) << 20) |
                           ((uint64_t)kind << 48) | ((uint64_t)tag << 56);
    return (jlong)token;
}

AgniJniSessionParts agni_jni_session_decode(jlong token)
{
    const uint64_t u = (uint64_t)token;
    AgniJniSessionParts p;
    p.slot = (uint32_t)(u & 0xFFFFFu);
    p.generation = (uint32_t)((u >> 20) & 0x0FFFFFFFu);
    p.kind = (uint8_t)((u >> 48) & 0xFFu);
    p.tag = (uint8_t)((u >> 56) & 0xFFu);
    return p;
}

AgniJniStatus agni_jni_session_table_create(uint32_t capacity, uint64_t table_nonce, AgniJniSessionTable** out_table)
{
    if (!out_table || capacity == 0 || capacity > AGNI_JNI_SESSION_MAX_SLOTS)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    *out_table = NULL;

    AgniJniSessionTable* table = (AgniJniSessionTable*)calloc(1, sizeof(AgniJniSessionTable));
    if (!table)
    {
        return AGNI_JNI_ERR_OOM;
    }
    table->slots = (SessionSlot*)calloc(capacity, sizeof(SessionSlot));
    if (!table->slots)
    {
        free(table);
        return AGNI_JNI_ERR_OOM;
    }
    agni_mutex_init(&table->lock);
    table->capacity = capacity;
    table->nonce = table_nonce ^ 0x51A9D3C7B2E4F109ULL;
    for (uint32_t i = 0; i < capacity; ++i)
    {
        table->slots[i].generation = 1u;
    }
    *out_table = table;
    return AGNI_JNI_OK;
}

void agni_jni_session_table_destroy(AgniJniSessionTable* table)
{
    if (!table)
    {
        return;
    }
    for (uint32_t i = 0; i < table->capacity; ++i)
    {
        SessionSlot* s = &table->slots[i];
        if (s->state == SLOT_ACTIVE || s->state == SLOT_CLOSING)
        {
            if (s->destroy_fn && s->payload)
            {
                s->destroy_fn(s->payload);
            }
        }
    }
    agni_mutex_destroy(&table->lock);
    free(table->slots);
    free(table);
}

AgniJniStatus agni_jni_session_create(AgniJniSessionTable* table, uint8_t kind, void* payload,
                                      AgniJniSessionDestroyFn destroy_fn, jlong* out_token)
{
    if (!table || !out_token || kind == 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    *out_token = AGNI_JNI_SESSION_INVALID;

    agni_mutex_lock(&table->lock);
    for (uint32_t i = 0; i < table->capacity; ++i)
    {
        SessionSlot* s = &table->slots[i];
        if (s->state == SLOT_EMPTY)
        {
            s->state = SLOT_ACTIVE;
            s->kind = kind;
            s->active_borrows = 0;
            s->payload = payload;
            s->destroy_fn = destroy_fn;
            const uint32_t gen = s->generation;
            table->live_count++;
            const jlong tok = encode_session_token(table->nonce, kind, i, gen);
            agni_mutex_unlock(&table->lock);
            *out_token = tok;
            return AGNI_JNI_OK;
        }
    }
    agni_mutex_unlock(&table->lock);
    return AGNI_JNI_ERR_BUSY;
}

static AgniJniStatus validate_token_locked(AgniJniSessionTable* table, jlong token, uint8_t expected_kind,
                                           SessionSlot** out_slot)
{
    if (token == AGNI_JNI_SESSION_INVALID || expected_kind == 0)
    {
        return AGNI_JNI_ERR_STALE_TOKEN;
    }
    const AgniJniSessionParts p = agni_jni_session_decode(token);
    if (p.generation == 0 || p.kind == 0 || p.slot >= table->capacity)
    {
        return AGNI_JNI_ERR_STALE_TOKEN;
    }
    const uint8_t expected_tag = compute_session_tag(table->nonce, p.kind, p.slot, p.generation);
    if (p.tag != expected_tag)
    {
        return AGNI_JNI_ERR_STALE_TOKEN;
    }
    if (p.kind != expected_kind)
    {
        return AGNI_JNI_ERR_WRONG_SESSION;
    }

    SessionSlot* s = &table->slots[p.slot];
    if (s->generation != p.generation)
    {
        return AGNI_JNI_ERR_STALE_TOKEN;
    }
    if (s->state == SLOT_EMPTY || s->state == SLOT_TOMBSTONED)
    {
        return AGNI_JNI_ERR_CLOSED_SESSION;
    }
    if (s->kind != expected_kind)
    {
        return AGNI_JNI_ERR_WRONG_SESSION;
    }
    *out_slot = s;
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_session_borrow(AgniJniSessionTable* table, jlong token, uint8_t expected_kind,
                                      void** out_payload)
{
    if (!table || !out_payload)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    *out_payload = NULL;

    agni_mutex_lock(&table->lock);
    SessionSlot* s = NULL;
    const AgniJniStatus st = validate_token_locked(table, token, expected_kind, &s);
    if (st != AGNI_JNI_OK)
    {
        agni_mutex_unlock(&table->lock);
        return st;
    }
    if (s->state != SLOT_ACTIVE)
    {
        agni_mutex_unlock(&table->lock);
        return AGNI_JNI_ERR_CLOSED_SESSION;
    }
    s->active_borrows++;
    *out_payload = s->payload;
    agni_mutex_unlock(&table->lock);
    return AGNI_JNI_OK;
}

static void retire_slot_locked(AgniJniSessionTable* table, SessionSlot* s, AgniJniSessionDestroyFn* out_destroy,
                               void** out_payload)
{
    *out_destroy = s->destroy_fn;
    *out_payload = s->payload;
    s->destroy_fn = NULL;
    s->payload = NULL;
    s->kind = 0;
    s->active_borrows = 0;
    if (table->live_count > 0)
    {
        table->live_count--;
    }
    if (s->generation >= AGNI_JNI_SESSION_MAX_GEN)
    {
        s->state = SLOT_TOMBSTONED;
    }
    else
    {
        s->generation++;
        s->state = SLOT_EMPTY;
    }
}

void agni_jni_session_release_borrow(AgniJniSessionTable* table, jlong token)
{
    if (!table || token == AGNI_JNI_SESSION_INVALID)
    {
        return;
    }
    const AgniJniSessionParts p = agni_jni_session_decode(token);
    AgniJniSessionDestroyFn destroy_fn = NULL;
    void* payload = NULL;

    agni_mutex_lock(&table->lock);
    if (p.slot < table->capacity)
    {
        SessionSlot* s = &table->slots[p.slot];
        if (s->generation == p.generation && s->active_borrows > 0)
        {
            s->active_borrows--;
            if (s->state == SLOT_CLOSING && s->active_borrows == 0)
            {
                retire_slot_locked(table, s, &destroy_fn, &payload);
            }
        }
    }
    agni_mutex_unlock(&table->lock);

    if (destroy_fn)
    {
        destroy_fn(payload);
    }
}

AgniJniStatus agni_jni_session_close(AgniJniSessionTable* table, jlong token, uint8_t expected_kind)
{
    if (!table)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    AgniJniSessionDestroyFn destroy_fn = NULL;
    void* payload = NULL;

    agni_mutex_lock(&table->lock);
    SessionSlot* s = NULL;
    const AgniJniStatus st = validate_token_locked(table, token, expected_kind, &s);
    if (st != AGNI_JNI_OK)
    {
        agni_mutex_unlock(&table->lock);
        return st;
    }
    if (s->state == SLOT_CLOSING)
    {
        agni_mutex_unlock(&table->lock);
        return AGNI_JNI_ERR_CLOSED_SESSION;
    }
    s->state = SLOT_CLOSING;
    if (s->active_borrows == 0)
    {
        retire_slot_locked(table, s, &destroy_fn, &payload);
    }
    agni_mutex_unlock(&table->lock);

    if (destroy_fn)
    {
        destroy_fn(payload);
    }
    return AGNI_JNI_OK;
}

bool agni_jni_session_is_alive(AgniJniSessionTable* table, jlong token, uint8_t expected_kind)
{
    if (!table)
    {
        return false;
    }
    agni_mutex_lock(&table->lock);
    SessionSlot* s = NULL;
    const AgniJniStatus st = validate_token_locked(table, token, expected_kind, &s);
    const bool alive = (st == AGNI_JNI_OK && s->state == SLOT_ACTIVE);
    agni_mutex_unlock(&table->lock);
    return alive;
}

uint32_t agni_jni_session_live_count(AgniJniSessionTable* table)
{
    if (!table)
    {
        return 0;
    }
    agni_mutex_lock(&table->lock);
    const uint32_t count = table->live_count;
    agni_mutex_unlock(&table->lock);
    return count;
}

// ---------------------------------------------------------------------------
// 6. JavaVM* holder, class cache, thread attachment, local frames, exceptions
// ---------------------------------------------------------------------------

static _Atomic(JavaVM*) g_java_vm = NULL;

static _Atomic(uint64_t) g_cnt_frames_pushed = 0;
static _Atomic(uint64_t) g_cnt_frames_popped = 0;
static _Atomic(uint64_t) g_cnt_global_created = 0;
static _Atomic(uint64_t) g_cnt_global_deleted = 0;
static _Atomic(uint64_t) g_cnt_threads_attached = 0;
static _Atomic(uint64_t) g_cnt_threads_detached = 0;
static _Atomic(uint64_t) g_cnt_pending_exc_hits = 0;

#define AGNI_JNI_CLASS_CACHE_MAX 64

typedef struct CachedClassEntry
{
    bool in_use;
    char key[96];
    jclass global_ref;
} CachedClassEntry;

static AgniMutex g_class_cache_lock = AGNI_MUTEX_INIT;
static CachedClassEntry g_class_cache[AGNI_JNI_CLASS_CACHE_MAX];

AgniJniStatus agni_jni_set_java_vm(JavaVM* vm)
{
    if (!vm)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    atomic_store_explicit(&g_java_vm, vm, memory_order_release);
    return AGNI_JNI_OK;
}

JavaVM* agni_jni_get_java_vm(void)
{
    return atomic_load_explicit(&g_java_vm, memory_order_acquire);
}

void agni_jni_clear_java_vm(JavaVM* expected_vm)
{
    JavaVM* cur = expected_vm;
    (void)atomic_compare_exchange_strong_explicit(&g_java_vm, &cur, NULL, memory_order_acq_rel, memory_order_acquire);
}

AgniJniStatus agni_jni_get_ref_counters(AgniJniRefCounters* out_counters)
{
    if (!out_counters)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    out_counters->local_frames_pushed = atomic_load(&g_cnt_frames_pushed);
    out_counters->local_frames_popped = atomic_load(&g_cnt_frames_popped);
    out_counters->global_refs_created = atomic_load(&g_cnt_global_created);
    out_counters->global_refs_deleted = atomic_load(&g_cnt_global_deleted);
    out_counters->threads_attached = atomic_load(&g_cnt_threads_attached);
    out_counters->threads_detached = atomic_load(&g_cnt_threads_detached);
    out_counters->pending_exception_hits = atomic_load(&g_cnt_pending_exc_hits);
    return AGNI_JNI_OK;
}

void agni_jni_reset_ref_counters(void)
{
    atomic_store(&g_cnt_frames_pushed, 0);
    atomic_store(&g_cnt_frames_popped, 0);
    atomic_store(&g_cnt_global_created, 0);
    atomic_store(&g_cnt_global_deleted, 0);
    atomic_store(&g_cnt_threads_attached, 0);
    atomic_store(&g_cnt_threads_detached, 0);
    atomic_store(&g_cnt_pending_exc_hits, 0);
}

AgniJniStatus agni_jni_cache_class(JNIEnv* env, const char* key, const char* binary_class_name,
                                   jclass* out_global_class)
{
    if (!env || !key || !binary_class_name || key[0] == '\0' || binary_class_name[0] == '\0')
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (strlen(key) >= sizeof(g_class_cache[0].key))
    {
        return AGNI_JNI_ERR_OVERFLOW;
    }
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }

    jclass local_cls = (*env)->FindClass(env, binary_class_name);
    if (agni_jni_has_pending_exception(env))
    {
        if (local_cls)
        {
            (*env)->DeleteLocalRef(env, local_cls);
        }
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (!local_cls)
    {
        return AGNI_JNI_ERR_UNAVAILABLE;
    }

    jclass global_cls = (jclass)(*env)->NewGlobalRef(env, local_cls);
    (*env)->DeleteLocalRef(env, local_cls);
    if (agni_jni_has_pending_exception(env))
    {
        if (global_cls)
        {
            (*env)->DeleteGlobalRef(env, global_cls);
        }
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if (!global_cls)
    {
        return AGNI_JNI_ERR_OOM;
    }
    atomic_fetch_add(&g_cnt_global_created, 1);

    jclass old_ref = NULL;
    bool stored = false;
    agni_mutex_lock(&g_class_cache_lock);
    for (size_t i = 0; i < AGNI_JNI_CLASS_CACHE_MAX; ++i)
    {
        if (g_class_cache[i].in_use && strcmp(g_class_cache[i].key, key) == 0)
        {
            old_ref = g_class_cache[i].global_ref;
            g_class_cache[i].global_ref = global_cls;
            stored = true;
            break;
        }
    }
    if (!stored)
    {
        for (size_t i = 0; i < AGNI_JNI_CLASS_CACHE_MAX; ++i)
        {
            if (!g_class_cache[i].in_use)
            {
                g_class_cache[i].in_use = true;
                size_t len = strlen(key);
                memcpy(g_class_cache[i].key, key, len + 1);
                g_class_cache[i].global_ref = global_cls;
                stored = true;
                break;
            }
        }
    }
    agni_mutex_unlock(&g_class_cache_lock);

    if (old_ref)
    {
        (*env)->DeleteGlobalRef(env, old_ref);
        atomic_fetch_add(&g_cnt_global_deleted, 1);
    }
    if (!stored)
    {
        (*env)->DeleteGlobalRef(env, global_cls);
        atomic_fetch_add(&g_cnt_global_deleted, 1);
        return AGNI_JNI_ERR_BUSY;
    }
    if (out_global_class)
    {
        *out_global_class = global_cls;
    }
    return AGNI_JNI_OK;
}

jclass agni_jni_get_cached_class(const char* key)
{
    if (!key)
    {
        return NULL;
    }
    jclass found = NULL;
    agni_mutex_lock(&g_class_cache_lock);
    for (size_t i = 0; i < AGNI_JNI_CLASS_CACHE_MAX; ++i)
    {
        if (g_class_cache[i].in_use && strcmp(g_class_cache[i].key, key) == 0)
        {
            found = g_class_cache[i].global_ref;
            break;
        }
    }
    agni_mutex_unlock(&g_class_cache_lock);
    return found;
}

void agni_jni_release_cached_classes(JNIEnv* env)
{
    jclass to_delete[AGNI_JNI_CLASS_CACHE_MAX];
    size_t count = 0;

    agni_mutex_lock(&g_class_cache_lock);
    for (size_t i = 0; i < AGNI_JNI_CLASS_CACHE_MAX; ++i)
    {
        if (g_class_cache[i].in_use)
        {
            to_delete[count++] = g_class_cache[i].global_ref;
            g_class_cache[i].in_use = false;
            g_class_cache[i].global_ref = NULL;
            g_class_cache[i].key[0] = '\0';
        }
    }
    agni_mutex_unlock(&g_class_cache_lock);

    if (env)
    {
        for (size_t i = 0; i < count; ++i)
        {
            if (to_delete[i])
            {
                (*env)->DeleteGlobalRef(env, to_delete[i]);
                atomic_fetch_add(&g_cnt_global_deleted, 1);
            }
        }
    }
}

AgniJniStatus agni_jni_thread_attach(AgniJniThreadGuard* out_guard)
{
    if (!out_guard)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    memset(out_guard, 0, sizeof(*out_guard));

    JavaVM* vm = agni_jni_get_java_vm();
    if (!vm)
    {
        return AGNI_JNI_ERR_UNAVAILABLE;
    }

    JNIEnv* env = NULL;
    jint rc = (*vm)->GetEnv(vm, (void**)&env, JNI_VERSION_1_6);
    if (rc == JNI_OK && env)
    {
        out_guard->vm = vm;
        out_guard->env = env;
        out_guard->attached_by_guard = false;
        out_guard->active = true;
        return AGNI_JNI_OK;
    }
    if (rc == JNI_EDETACHED)
    {
        JavaVMAttachArgs args;
        args.version = JNI_VERSION_1_6;
        args.name = "agni-worker";
        args.group = NULL;
#if defined(__ANDROID__)
        rc = (*vm)->AttachCurrentThread(vm, &env, &args);
#else
        rc = (*vm)->AttachCurrentThread(vm, (void**)&env, &args);
#endif
        if (rc != JNI_OK || !env)
        {
            return AGNI_JNI_ERR_INTERNAL_FAULT;
        }
        atomic_fetch_add(&g_cnt_threads_attached, 1);
        out_guard->vm = vm;
        out_guard->env = env;
        out_guard->attached_by_guard = true;
        out_guard->active = true;
        return AGNI_JNI_OK;
    }
    return AGNI_JNI_ERR_UNSUPPORTED_FEATURE;
}

void agni_jni_thread_detach(AgniJniThreadGuard* guard)
{
    if (!guard || !guard->active)
    {
        return;
    }
    if (guard->attached_by_guard && guard->vm)
    {
        (void)(*guard->vm)->DetachCurrentThread(guard->vm);
        atomic_fetch_add(&g_cnt_threads_detached, 1);
    }
    memset(guard, 0, sizeof(*guard));
}

AgniJniStatus agni_jni_local_frame_push(JNIEnv* env, jint capacity, AgniJniLocalFrame* out_frame)
{
    if (!env || !out_frame || capacity <= 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    memset(out_frame, 0, sizeof(*out_frame));

    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    if ((*env)->PushLocalFrame(env, capacity) != JNI_OK)
    {
        return agni_jni_has_pending_exception(env) ? AGNI_JNI_ERR_PENDING_EXCEPTION : AGNI_JNI_ERR_OOM;
    }
    atomic_fetch_add(&g_cnt_frames_pushed, 1);
    out_frame->env = env;
    out_frame->active = true;
    return AGNI_JNI_OK;
}

jobject agni_jni_local_frame_pop(AgniJniLocalFrame* frame, jobject result_ref)
{
    if (!frame || !frame->active || !frame->env)
    {
        return result_ref;
    }
    JNIEnv* env = frame->env;
    frame->active = false;
    frame->env = NULL;
    jobject out = (*env)->PopLocalFrame(env, result_ref);
    atomic_fetch_add(&g_cnt_frames_popped, 1);
    return out;
}

bool agni_jni_has_pending_exception(JNIEnv* env)
{
    if (!env)
    {
        return false;
    }
    if ((*env)->ExceptionCheck(env) != JNI_FALSE)
    {
        atomic_fetch_add(&g_cnt_pending_exc_hits, 1);
        return true;
    }
    return false;
}

AgniJniStatus agni_jni_check_no_pending_exception(JNIEnv* env)
{
    if (!env)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    return agni_jni_has_pending_exception(env) ? AGNI_JNI_ERR_PENDING_EXCEPTION : AGNI_JNI_OK;
}

AgniJniStatus agni_jni_throw_status_if_clear(JNIEnv* env, AgniJniStatus status, const char* message)
{
    if (!env)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (status == AGNI_JNI_OK)
    {
        return AGNI_JNI_OK;
    }
    // Never double-throw or blanket-clear an existing pending exception!
    if (agni_jni_has_pending_exception(env))
    {
        return AGNI_JNI_ERR_PENDING_EXCEPTION;
    }
    const char* exc_name = agni_jni_status_exception_class(status);
    jclass exc_cls = (*env)->FindClass(env, exc_name);
    if (!exc_cls)
    {
        return AGNI_JNI_ERR_UNAVAILABLE;
    }
    const char* msg = (message && message[0] != '\0') ? message : agni_jni_status_name(status);
    (void)(*env)->ThrowNew(env, exc_cls, msg);
    (*env)->DeleteLocalRef(env, exc_cls);
    return status;
}

// ---------------------------------------------------------------------------
// 7. Bounded async request tracker
// ---------------------------------------------------------------------------

typedef struct AsyncSlot
{
    bool in_use;
    uint64_t request_id;
    jlong session_token;
    uint32_t session_generation;
    _Atomic(int) state;
    AgniJniAsyncCallbackFn callback;
    void* user_ctx;
    AgniJniPayloadReleaseFn release_fn;
} AsyncSlot;

struct AgniJniAsyncTracker
{
    AgniMutex lock;
    uint32_t max_in_flight;
    uint32_t in_flight_count;
    uint64_t main_thread_id;
    uint64_t next_request_id;
    AsyncSlot* slots;
};

AgniJniStatus agni_jni_async_tracker_create(uint32_t max_in_flight, uint64_t main_thread_id,
                                            AgniJniAsyncTracker** out_tracker)
{
    if (!out_tracker || max_in_flight == 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    *out_tracker = NULL;

    AgniJniAsyncTracker* tracker = (AgniJniAsyncTracker*)calloc(1, sizeof(AgniJniAsyncTracker));
    if (!tracker)
    {
        return AGNI_JNI_ERR_OOM;
    }
    tracker->slots = (AsyncSlot*)calloc(max_in_flight, sizeof(AsyncSlot));
    if (!tracker->slots)
    {
        free(tracker);
        return AGNI_JNI_ERR_OOM;
    }
    agni_mutex_init(&tracker->lock);
    tracker->max_in_flight = max_in_flight;
    tracker->main_thread_id = main_thread_id;
    tracker->next_request_id = 1u;
    *out_tracker = tracker;
    return AGNI_JNI_OK;
}

void agni_jni_async_tracker_destroy(AgniJniAsyncTracker* tracker)
{
    if (!tracker)
    {
        return;
    }
    agni_mutex_destroy(&tracker->lock);
    free(tracker->slots);
    free(tracker);
}

AgniJniStatus agni_jni_async_submit(AgniJniAsyncTracker* tracker, jlong session_token, uint32_t session_generation,
                                    AgniJniAsyncCallbackFn callback, void* user_ctx, AgniJniPayloadReleaseFn release_fn,
                                    uint64_t* out_request_id)
{
    if (!tracker || !out_request_id || session_generation == 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    *out_request_id = 0;

    agni_mutex_lock(&tracker->lock);
    for (uint32_t i = 0; i < tracker->max_in_flight; ++i)
    {
        AsyncSlot* s = &tracker->slots[i];
        if (!s->in_use)
        {
            const uint64_t id = tracker->next_request_id++;
            s->in_use = true;
            s->request_id = id;
            s->session_token = session_token;
            s->session_generation = session_generation;
            atomic_store_explicit(&s->state, (int)AGNI_JNI_ASYNC_PENDING, memory_order_release);
            s->callback = callback;
            s->user_ctx = user_ctx;
            s->release_fn = release_fn;
            tracker->in_flight_count++;
            agni_mutex_unlock(&tracker->lock);
            *out_request_id = id;
            return AGNI_JNI_OK;
        }
    }
    agni_mutex_unlock(&tracker->lock);
    return AGNI_JNI_ERR_BUSY;
}

AgniJniStatus agni_jni_async_cancel(AgniJniAsyncTracker* tracker, uint64_t request_id)
{
    if (!tracker || request_id == 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }

    agni_mutex_lock(&tracker->lock);
    for (uint32_t i = 0; i < tracker->max_in_flight; ++i)
    {
        AsyncSlot* s = &tracker->slots[i];
        if (s->in_use && s->request_id == request_id)
        {
            int expected = (int)AGNI_JNI_ASYNC_PENDING;
            const bool won = atomic_compare_exchange_strong_explicit(
                &s->state, &expected, (int)AGNI_JNI_ASYNC_CANCELLED, memory_order_acq_rel, memory_order_acquire);
            agni_mutex_unlock(&tracker->lock);
            return won ? AGNI_JNI_OK : AGNI_JNI_ERR_STALE_TOKEN;
        }
    }
    agni_mutex_unlock(&tracker->lock);
    return AGNI_JNI_ERR_STALE_TOKEN;
}

uint32_t agni_jni_async_cancel_session(AgniJniAsyncTracker* tracker, jlong session_token, uint32_t session_generation)
{
    if (!tracker)
    {
        return 0;
    }
    uint32_t cancelled = 0;
    agni_mutex_lock(&tracker->lock);
    for (uint32_t i = 0; i < tracker->max_in_flight; ++i)
    {
        AsyncSlot* s = &tracker->slots[i];
        if (s->in_use && s->session_token == session_token && s->session_generation == session_generation)
        {
            int expected = (int)AGNI_JNI_ASYNC_PENDING;
            if (atomic_compare_exchange_strong_explicit(&s->state, &expected, (int)AGNI_JNI_ASYNC_CANCELLED,
                                                        memory_order_acq_rel, memory_order_acquire))
            {
                cancelled++;
            }
        }
    }
    agni_mutex_unlock(&tracker->lock);
    return cancelled;
}

AgniJniStatus agni_jni_async_finish(AgniJniAsyncTracker* tracker, uint64_t request_id, uint32_t session_generation,
                                    AgniJniAsyncState target_state, AgniJniStatus status, void* payload,
                                    bool require_main_thread, bool* out_payload_released)
{
    if (out_payload_released)
    {
        *out_payload_released = false;
    }
    if (!tracker || request_id == 0 || session_generation == 0)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    if (target_state != AGNI_JNI_ASYNC_COMPLETED && target_state != AGNI_JNI_ASYNC_FAILED)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }

    if (require_main_thread && tracker->main_thread_id != 0 && agni_jni_current_thread_id() != tracker->main_thread_id)
    {
        return AGNI_JNI_ERR_THREAD_AFFINITY;
    }

    AgniJniAsyncCallbackFn callback = NULL;
    void* user_ctx = NULL;
    AgniJniPayloadReleaseFn release_fn = NULL;
    jlong session_token = AGNI_JNI_SESSION_INVALID;
    bool won_transition = false;
    bool was_cancelled = false;
    bool wrong_gen = false;
    bool found = false;

    agni_mutex_lock(&tracker->lock);
    for (uint32_t i = 0; i < tracker->max_in_flight; ++i)
    {
        AsyncSlot* s = &tracker->slots[i];
        if (s->in_use && s->request_id == request_id)
        {
            found = true;
            if (s->session_generation != session_generation)
            {
                wrong_gen = true;
                release_fn = s->release_fn;
                break;
            }
            callback = s->callback;
            user_ctx = s->user_ctx;
            release_fn = s->release_fn;
            session_token = s->session_token;

            int expected = (int)AGNI_JNI_ASYNC_PENDING;
            won_transition = atomic_compare_exchange_strong_explicit(&s->state, &expected, (int)target_state,
                                                                     memory_order_acq_rel, memory_order_acquire);
            if (!won_transition && expected == (int)AGNI_JNI_ASYNC_CANCELLED)
            {
                was_cancelled = true;
            }

            // Retire slot exactly once on finish so in-flight count drains cleanly.
            s->in_use = false;
            s->callback = NULL;
            s->user_ctx = NULL;
            s->release_fn = NULL;
            if (tracker->in_flight_count > 0)
            {
                tracker->in_flight_count--;
            }
            break;
        }
    }
    agni_mutex_unlock(&tracker->lock);

    if (!found)
    {
        return AGNI_JNI_ERR_STALE_TOKEN;
    }
    if (wrong_gen)
    {
        if (payload && release_fn)
        {
            release_fn(payload);
            if (out_payload_released)
            {
                *out_payload_released = true;
            }
        }
        return AGNI_JNI_ERR_STALE_TOKEN;
    }
    if (was_cancelled || !won_transition)
    {
        if (payload && release_fn)
        {
            release_fn(payload);
            if (out_payload_released)
            {
                *out_payload_released = true;
            }
        }
        return was_cancelled ? AGNI_JNI_ERR_CANCELLED : AGNI_JNI_ERR_STALE_TOKEN;
    }

    if (callback)
    {
        callback(request_id, session_token, target_state, status, payload, user_ctx);
    }
    else if (payload && release_fn)
    {
        release_fn(payload);
        if (out_payload_released)
        {
            *out_payload_released = true;
        }
    }
    return AGNI_JNI_OK;
}

AgniJniStatus agni_jni_async_get_state(AgniJniAsyncTracker* tracker, uint64_t request_id, AgniJniAsyncState* out_state)
{
    if (!tracker || request_id == 0 || !out_state)
    {
        return AGNI_JNI_ERR_INVALID_ARGUMENT;
    }
    agni_mutex_lock(&tracker->lock);
    for (uint32_t i = 0; i < tracker->max_in_flight; ++i)
    {
        AsyncSlot* s = &tracker->slots[i];
        if (s->in_use && s->request_id == request_id)
        {
            *out_state = (AgniJniAsyncState)atomic_load_explicit(&s->state, memory_order_acquire);
            agni_mutex_unlock(&tracker->lock);
            return AGNI_JNI_OK;
        }
    }
    agni_mutex_unlock(&tracker->lock);
    return AGNI_JNI_ERR_STALE_TOKEN;
}

uint32_t agni_jni_async_in_flight_count(AgniJniAsyncTracker* tracker)
{
    if (!tracker)
    {
        return 0;
    }
    agni_mutex_lock(&tracker->lock);
    const uint32_t c = tracker->in_flight_count;
    agni_mutex_unlock(&tracker->lock);
    return c;
}
