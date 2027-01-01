/*
 * Independent pure C/NDK reference control library (ZERO Agni code).
 * Provides baseline checked arithmetic and bounded UTF-8 transform semantics
 * for comparison against Agni A3/A4 native library & JNI outputs (QA-01).
 */
#include <jni.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Status codes matching reference control contract */
enum RefStatus {
    REF_OK = 0,
    REF_ERR_INVALID_ARG = 1,
    REF_ERR_OVERFLOW = 2,
    REF_ERR_BUFFER_TOO_SMALL = 3,
    REF_ERR_INVALID_UTF8 = 4
};

__attribute__((visibility("default")))
int32_t ref_total(int64_t quantity, int64_t unit_price_cents, int64_t* out_total) {
    if (out_total == NULL || quantity < 0 || unit_price_cents < 0) {
        return REF_ERR_INVALID_ARG;
    }
    if (quantity > 0 && unit_price_cents > INT64_MAX / quantity) {
        return REF_ERR_OVERFLOW;
    }
    *out_total = quantity * unit_price_cents;
    return REF_OK;
}

static int validate_utf8(const uint8_t* bytes, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t b0 = bytes[i];
        if (b0 <= 0x7F) {
            i += 1;
        } else if ((b0 & 0xE0) == 0xC0) {
            if (i + 1 >= len) return 0;
            uint8_t b1 = bytes[i + 1];
            if ((b1 & 0xC0) != 0x80 || b0 < 0xC2) return 0;
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0) {
            if (i + 2 >= len) return 0;
            uint8_t b1 = bytes[i + 1];
            uint8_t b2 = bytes[i + 2];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return 0;
            if (b0 == 0xE0 && b1 < 0xA0) return 0;
            if (b0 == 0xED && b1 >= 0xA0) return 0; /* Reject UTF-16 surrogates */
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0) {
            if (i + 3 >= len) return 0;
            uint8_t b1 = bytes[i + 1];
            uint8_t b2 = bytes[i + 2];
            uint8_t b3 = bytes[i + 3];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return 0;
            if (b0 == 0xF0 && b1 < 0x90) return 0;
            if (b0 > 0xF4 || (b0 == 0xF4 && b1 >= 0x90)) return 0;
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

__attribute__((visibility("default")))
int32_t ref_transform(const uint8_t* in_bytes, size_t in_len,
                      uint8_t* out_bytes, size_t out_cap, size_t* out_len) {
    if (out_len == NULL) {
        return REF_ERR_INVALID_ARG;
    }
    if (in_len > 0 && in_bytes == NULL) {
        return REF_ERR_INVALID_ARG;
    }
    if (in_len > 0 && !validate_utf8(in_bytes, in_len)) {
        return REF_ERR_INVALID_UTF8;
    }
    if (out_cap < in_len) {
        *out_len = in_len;
        return REF_ERR_BUFFER_TOO_SMALL;
    }
    if (in_len > 0) {
        if (out_bytes == NULL) {
            return REF_ERR_INVALID_ARG;
        }
        memmove(out_bytes, in_bytes, in_len);
        /* Deterministic ASCII uppercase transform; preserves non-ASCII UTF-8 & embedded NUL */
        for (size_t i = 0; i < in_len; ++i) {
            if (out_bytes[i] >= 'a' && out_bytes[i] <= 'z') {
                out_bytes[i] = (uint8_t)(out_bytes[i] - ('a' - 'A'));
            }
        }
    }
    *out_len = in_len;
    return REF_OK;
}

static jlong JNICALL jni_ref_total(JNIEnv* env, jobject thiz, jlong quantity, jlong price_cents) {
    (void)thiz;
    int64_t total = 0;
    int32_t status = ref_total((int64_t)quantity, (int64_t)price_cents, &total);
    if (status != REF_OK) {
        jclass ex = (*env)->FindClass(env, "java/lang/IllegalArgumentException");
        if (ex != NULL) {
            (*env)->ThrowNew(env, ex, status == REF_ERR_OVERFLOW ? "overflow" : "invalid_arg");
            (*env)->DeleteLocalRef(env, ex);
        }
        return 0;
    }
    return (jlong)total;
}

static jbyteArray JNICALL jni_ref_transform(JNIEnv* env, jobject thiz, jbyteArray input) {
    (void)thiz;
    if (input == NULL) {
        return NULL;
    }
    jsize len = (*env)->GetArrayLength(env, input);
    if (len < 0) {
        return NULL;
    }
    size_t ulen = (size_t)len;
    uint8_t* buf = (ulen > 0) ? (uint8_t*)malloc(ulen) : NULL;
    if (ulen > 0 && buf == NULL) {
        return NULL;
    }
    if (ulen > 0) {
        (*env)->GetByteArrayRegion(env, input, 0, len, (jbyte*)buf);
    }
    size_t out_len = 0;
    int32_t status = ref_transform(buf, ulen, buf, ulen, &out_len);
    if (status != REF_OK) {
        free(buf);
        jclass ex = (*env)->FindClass(env, "java/lang/IllegalArgumentException");
        if (ex != NULL) {
            (*env)->ThrowNew(env, ex, "invalid_utf8");
            (*env)->DeleteLocalRef(env, ex);
        }
        return NULL;
    }
    jbyteArray out = (*env)->NewByteArray(env, (jsize)out_len);
    if (out != NULL && out_len > 0) {
        (*env)->SetByteArrayRegion(env, out, 0, (jsize)out_len, (const jbyte*)buf);
    }
    free(buf);
    return out;
}

static const JNINativeMethod k_ref_methods[] = {
    {"nativeTotal", "(JJ)J", (void*)jni_ref_total},
    {"nativeTransform", "([B)[B", (void*)jni_ref_transform},
};

__attribute__((visibility("default")))
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)reserved;
    JNIEnv* env = NULL;
    if ((*vm)->GetEnv(vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK || env == NULL) {
        return JNI_ERR;
    }
    jclass cls = (*env)->FindClass(env, "dev/agni/reference/RefNative");
    if (cls == NULL) {
        return JNI_ERR;
    }
    jint rc = (*env)->RegisterNatives(
        env, cls, k_ref_methods, (jint)(sizeof(k_ref_methods) / sizeof(k_ref_methods[0])));
    (*env)->DeleteLocalRef(env, cls);
    return (rc == JNI_OK) ? JNI_VERSION_1_6 : JNI_ERR;
}
