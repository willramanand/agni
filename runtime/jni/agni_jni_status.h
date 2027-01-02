// Agni Android JNI runtime bridge: stable typed status codes.
// C11, zero exceptions, shared across binding adapters and host/NDK tests.

#ifndef AGNI_JNI_STATUS_H
#define AGNI_JNI_STATUS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    typedef enum AgniJniStatus
    {
        AGNI_JNI_OK = 0,
        AGNI_JNI_ERR_INVALID_ARGUMENT = 1,
        AGNI_JNI_ERR_OVERFLOW = 2,
        AGNI_JNI_ERR_CLOSED_SESSION = 3,
        AGNI_JNI_ERR_UNSUPPORTED_FEATURE = 4,
        AGNI_JNI_ERR_PERMISSION_DENIED = 5,
        AGNI_JNI_ERR_CANCELLED = 6,
        AGNI_JNI_ERR_UNAVAILABLE = 7,
        AGNI_JNI_ERR_OOM = 8,
        AGNI_JNI_ERR_BUSY = 9,
        AGNI_JNI_ERR_STALE_TOKEN = 10,
        AGNI_JNI_ERR_WRONG_SESSION = 11,
        AGNI_JNI_ERR_PENDING_EXCEPTION = 12,
        AGNI_JNI_ERR_INVALID_UTF = 13,
        AGNI_JNI_ERR_ALIGNMENT = 14,
        AGNI_JNI_ERR_THREAD_AFFINITY = 15,
        AGNI_JNI_ERR_INTERNAL_FAULT = 16
    } AgniJniStatus;

    const char* agni_jni_status_name(AgniJniStatus status);
    const char* agni_jni_status_exception_class(AgniJniStatus status);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // AGNI_JNI_STATUS_H
