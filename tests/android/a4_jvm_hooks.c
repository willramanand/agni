// Companion native test hooks for A4-04 negative cases, A4-05 ref counters,
// A4-06 worker thread attach/detach, and A4-07 disposable fatal child test.

#include "agni_jni_bridge.h"

#include <jni.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

// Test hook: triggers a pending Java exception without clearing it, then verifies
// agni_jni_check_no_pending_exception & agni_jni_throw_status_if_clear do NOT double-throw
// or blanket-clear it. Returns bitmask: 1=check caught pending, 2=throw refused double-throw.
static jint JNICALL hook_test_pending_exception(JNIEnv* env, jclass cls)
{
    (void)cls;
    jclass exc = (*env)->FindClass(env, "java/lang/IllegalStateException");
    if (!exc)
        return -1;
    (*env)->ThrowNew(env, exc, "original-pending-exc");
    (*env)->DeleteLocalRef(env, exc);

    jint mask = 0;
    if (agni_jni_check_no_pending_exception(env) == AGNI_JNI_ERR_PENDING_EXCEPTION)
    {
        mask |= 1;
    }
    if (agni_jni_throw_status_if_clear(env, AGNI_JNI_ERR_OVERFLOW, "must-not-replace") ==
        AGNI_JNI_ERR_PENDING_EXCEPTION)
    {
        mask |= 2;
    }
    // Leave original exception pending so Java caller can verify its exact message!
    return mask;
}

// Test hook: executes a balanced PushLocalFrame/PopLocalFrame around string creation (A4-05).
static jstring JNICALL hook_ref_frame_echo(JNIEnv* env, jclass cls, jstring input)
{
    (void)cls;
    AgniJniLocalFrame frame = {0};
    if (agni_jni_local_frame_push(env, 16, &frame) != AGNI_JNI_OK)
    {
        return NULL;
    }
    uint8_t* utf8 = NULL;
    size_t len = 0;
    AgniJniStatus st = agni_jni_string_to_utf8_strict(env, input, 65536u, &utf8, &len);
    jstring out = NULL;
    if (st == AGNI_JNI_OK)
    {
        (void)agni_jni_utf8_to_string_strict(env, utf8, len, &out);
        agni_jni_free(utf8);
    }
    else
    {
        (void)agni_jni_throw_status_if_clear(env, st, "hook_ref_frame_echo");
    }
    return (jstring)agni_jni_local_frame_pop(&frame, out);
}

// Test hook: returns [frames_pushed, frames_popped, global_created, global_deleted, attached, detached, pending_hits]
static jlongArray JNICALL hook_get_ref_counters(JNIEnv* env, jclass cls)
{
    (void)cls;
    AgniJniRefCounters c = {0};
    (void)agni_jni_get_ref_counters(&c);
    jlong vals[7] = {
        (jlong)c.local_frames_pushed,    (jlong)c.local_frames_popped, (jlong)c.global_refs_created,
        (jlong)c.global_refs_deleted,    (jlong)c.threads_attached,    (jlong)c.threads_detached,
        (jlong)c.pending_exception_hits,
    };
    jlongArray arr = (*env)->NewLongArray(env, 7);
    if (arr)
    {
        (*env)->SetLongArrayRegion(env, arr, 0, 7, vals);
    }
    return arr;
}

static void JNICALL hook_reset_ref_counters(JNIEnv* env, jclass cls)
{
    (void)env;
    (void)cls;
    agni_jni_reset_ref_counters();
}

// Test hook: A4-04 negative RegisterNatives checks (wrong class, missing method).
static jint JNICALL hook_test_bad_registrations(JNIEnv* env, jclass cls)
{
    (void)cls;
    jint mask = 0;

    // 1. Wrong class (non-existent)
    jclass missing_cls = (*env)->FindClass(env, "dev/agni/a4/DoesNotExist");
    if (!missing_cls && (*env)->ExceptionCheck(env))
    {
        (*env)->ExceptionClear(env);
        mask |= 1;
    }
    else if (missing_cls)
    {
        (*env)->DeleteLocalRef(env, missing_cls);
    }

    // 2. Missing method on valid class
    jclass target_cls = (*env)->FindClass(env, "dev/agni/a4/AgniA4Native");
    if (target_cls)
    {
        JNINativeMethod bad_method = {"noSuchNativeMethod", "()V", (void*)hook_reset_ref_counters};
        jint rc = (*env)->RegisterNatives(env, target_cls, &bad_method, 1);
        if (rc != JNI_OK && (*env)->ExceptionCheck(env))
        {
            (*env)->ExceptionClear(env);
            mask |= 2;
        }
        (*env)->DeleteLocalRef(env, target_cls);
    }
    return mask;
}

// Test hook: A4-04 session token negative tests (forged, stale, wrong kind, closed).
static void noop_destroy(void* p)
{
    (void)p;
}

static jint JNICALL hook_test_session_negatives(JNIEnv* env, jclass cls)
{
    (void)env;
    (void)cls;
    AgniJniSessionTable* table = NULL;
    if (agni_jni_session_table_create(4, 0x123456789ABCDEF0ULL, &table) != AGNI_JNI_OK)
        return -1;
    int payload = 123;
    jlong tok = 0;
    if (agni_jni_session_create(table, 3, &payload, noop_destroy, &tok) != AGNI_JNI_OK)
    {
        agni_jni_session_table_destroy(table);
        return -2;
    }
    jint mask = 0;
    void* out = NULL;
    if (agni_jni_session_borrow(table, tok ^ 0xFFLL, 3, &out) == AGNI_JNI_ERR_STALE_TOKEN)
        mask |= 1;
    if (agni_jni_session_borrow(table, tok, 4, &out) == AGNI_JNI_ERR_WRONG_SESSION)
        mask |= 2;
    if (agni_jni_session_close(table, tok, 3) == AGNI_JNI_OK)
        mask |= 4;
    if (agni_jni_session_borrow(table, tok, 3, &out) == AGNI_JNI_ERR_CLOSED_SESSION ||
        agni_jni_session_borrow(table, tok, 3, &out) == AGNI_JNI_ERR_STALE_TOKEN)
        mask |= 8;
    jlong tok2 = 0;
    if (agni_jni_session_create(table, 3, &payload, noop_destroy, &tok2) == AGNI_JNI_OK && tok2 != tok)
        mask |= 16;
    if (agni_jni_session_borrow(table, tok, 3, &out) == AGNI_JNI_ERR_STALE_TOKEN)
        mask |= 32;
    agni_jni_session_table_destroy(table);
    return mask;
}

// Test hook: A4-06 spawns native worker threads that attach via AgniJniThreadGuard,
// call Java string creation inside a local frame, and detach cleanly.
static _Atomic(int) g_worker_ok = 0;

#if defined(_WIN32)
static DWORD WINAPI jni_worker_fn(LPVOID arg)
{
#else
static void* jni_worker_fn(void* arg)
{
#endif
    (void)arg;
    AgniJniThreadGuard guard = {0};
    if (agni_jni_thread_attach(&guard) != AGNI_JNI_OK || !guard.attached_by_guard)
    {
#if defined(_WIN32)
        return 1;
#else
        return (void*)1;
#endif
    }
    AgniJniLocalFrame frame = {0};
    if (agni_jni_local_frame_push(guard.env, 8, &frame) == AGNI_JNI_OK)
    {
        const uint8_t msg[] = "worker-ok-\xF0\x9F\x9A\x80";
        jstring s = NULL;
        if (agni_jni_utf8_to_string_strict(guard.env, msg, sizeof(msg) - 1, &s) == AGNI_JNI_OK && s)
        {
            atomic_fetch_add(&g_worker_ok, 1);
        }
        (void)agni_jni_local_frame_pop(&frame, NULL);
    }
    agni_jni_thread_detach(&guard);
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

static jint JNICALL hook_test_worker_attach(JNIEnv* env, jclass cls, jint thread_count)
{
    (void)env;
    (void)cls;
    atomic_store(&g_worker_ok, 0);
    if (thread_count <= 0 || thread_count > 16)
        return -1;

    // Also test attaching on an already-attached JVM thread (attached_by_guard MUST be false!)
    AgniJniThreadGuard self_guard = {0};
    if (agni_jni_thread_attach(&self_guard) != AGNI_JNI_OK || self_guard.attached_by_guard)
    {
        return -2;
    }
    agni_jni_thread_detach(&self_guard); // Must NOT detach the JVM thread!

#if defined(_WIN32)
    HANDLE threads[16];
    for (jint i = 0; i < thread_count; ++i)
    {
        threads[i] = CreateThread(NULL, 0, jni_worker_fn, NULL, 0, NULL);
    }
    for (jint i = 0; i < thread_count; ++i)
    {
        if (threads[i])
        {
            WaitForSingleObject(threads[i], INFINITE);
            CloseHandle(threads[i]);
        }
    }
#else
    pthread_t threads[16];
    for (jint i = 0; i < thread_count; ++i)
    {
        (void)pthread_create(&threads[i], NULL, jni_worker_fn, NULL);
    }
    for (jint i = 0; i < thread_count; ++i)
    {
        (void)pthread_join(threads[i], NULL);
    }
#endif
    return (jint)atomic_load(&g_worker_ok);
}

// Test hook: A4-07 disposable child-process fatal abort trigger.
static void JNICALL hook_trigger_fatal_abort(JNIEnv* env, jclass cls)
{
    (void)env;
    (void)cls;
    fprintf(stderr, "AGNI_A4_DISPOSABLE_FATAL_TRIGGER\n");
    fflush(stderr);
    abort();
}

static const JNINativeMethod k_hook_methods[] = {
    {"testPendingException", "()I", (void*)hook_test_pending_exception},
    {"refFrameEcho", "(Ljava/lang/String;)Ljava/lang/String;", (void*)hook_ref_frame_echo},
    {"getRefCounters", "()[J", (void*)hook_get_ref_counters},
    {"resetRefCounters", "()V", (void*)hook_reset_ref_counters},
    {"testBadRegistrations", "()I", (void*)hook_test_bad_registrations},
    {"testSessionNegatives", "()I", (void*)hook_test_session_negatives},
    {"testWorkerAttach", "(I)I", (void*)hook_test_worker_attach},
    {"triggerFatalAbort", "()V", (void*)hook_trigger_fatal_abort},
};

#if defined(_WIN32)
__declspec(dllexport)
#elif defined(__GNUC__)
__attribute__((visibility("default")))
#endif
jint JNICALL Java_dev_agni_a4_AgniA4Hooks_registerHooks(JNIEnv* env, jclass cls)
{
    return (*env)->RegisterNatives(env, cls, k_hook_methods,
                                   (jint)(sizeof(k_hook_methods) / sizeof(k_hook_methods[0])));
}
