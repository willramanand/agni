// A4-03 / A4-04 / A4-06 pure C11 unit & concurrency stress tests for runtime/jni/agni_jni_bridge.c.
// Compiles and executes without requiring a JVM, and cross-compiles cleanly with Android NDK.

#include "agni_jni_bridge.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

static int g_failures = 0;

#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                                          \
            g_failures++;                                                                                              \
        }                                                                                                              \
    } while (0)

// ---------------------------------------------------------------------------
// 1. Scalar conversion & overflow tests
// ---------------------------------------------------------------------------
static void test_scalars(void)
{
    CHECK(agni_jni_jboolean_to_bool(0) == false, "jboolean 0 -> false");
    CHECK(agni_jni_jboolean_to_bool(1) == true, "jboolean 1 -> true");
    CHECK(agni_jni_jboolean_to_bool(255) == true, "jboolean 255 -> true");
    CHECK(agni_jni_bool_to_jboolean(false) == JNI_FALSE, "bool false -> JNI_FALSE");
    CHECK(agni_jni_bool_to_jboolean(true) == JNI_TRUE, "bool true -> JNI_TRUE");

    int8_t i8 = 0;
    CHECK(agni_jni_jint_to_i8(127, &i8) == AGNI_JNI_OK && i8 == 127, "i8 max");
    CHECK(agni_jni_jint_to_i8(128, &i8) == AGNI_JNI_ERR_OVERFLOW, "i8 overflow");
    CHECK(agni_jni_jint_to_i8(-129, &i8) == AGNI_JNI_ERR_OVERFLOW, "i8 underflow");

    uint8_t u8 = 0;
    CHECK(agni_jni_jint_to_u8(255, &u8) == AGNI_JNI_OK && u8 == 255, "u8 max");
    CHECK(agni_jni_jint_to_u8(-1, &u8) == AGNI_JNI_ERR_OVERFLOW, "u8 neg");
    CHECK(agni_jni_jint_to_u8(256, &u8) == AGNI_JNI_ERR_OVERFLOW, "u8 overflow");

    int16_t i16 = 0;
    CHECK(agni_jni_jint_to_i16(-32768, &i16) == AGNI_JNI_OK && i16 == -32768, "i16 min");
    CHECK(agni_jni_jint_to_i16(32768, &i16) == AGNI_JNI_ERR_OVERFLOW, "i16 overflow");

    uint16_t u16 = 0;
    CHECK(agni_jni_jint_to_u16(65535, &u16) == AGNI_JNI_OK && u16 == 65535, "u16 max");
    CHECK(agni_jni_jint_to_u16(-1, &u16) == AGNI_JNI_ERR_OVERFLOW, "u16 neg");

    uint32_t u32 = 0;
    CHECK(agni_jni_jint_to_u32(0, &u32) == AGNI_JNI_OK && u32 == 0, "u32 0");
    CHECK(agni_jni_jint_to_u32(-1, &u32) == AGNI_JNI_ERR_OVERFLOW, "u32 neg");

    int64_t r64 = 0;
    CHECK(agni_jni_checked_mul_i64(INT64_MAX, 2, &r64) == AGNI_JNI_ERR_OVERFLOW, "mul overflow");
    CHECK(agni_jni_checked_mul_i64(INT64_MIN, -1, &r64) == AGNI_JNI_ERR_OVERFLOW, "mul INT64_MIN * -1");
    CHECK(agni_jni_checked_mul_i64(123456, 789, &r64) == AGNI_JNI_OK && r64 == 97406784, "mul ok");
    CHECK(agni_jni_checked_add_i64(INT64_MAX, 1, &r64) == AGNI_JNI_ERR_OVERFLOW, "add overflow");
    CHECK(agni_jni_checked_add_i64(INT64_MIN, -1, &r64) == AGNI_JNI_ERR_OVERFLOW, "add underflow");
}

// ---------------------------------------------------------------------------
// 2. Full Unicode / embedded-NUL / supplementary / unpaired-surrogate corpus
// ---------------------------------------------------------------------------
static void check_roundtrip_strict(const uint16_t* u16, size_t u16_len, const uint8_t* expected_u8, size_t expected_len,
                                   const char* label)
{
    uint8_t u8[128];
    size_t u8_len = 0;
    AgniJniStatus st = agni_jni_utf16_to_utf8_strict(u16, u16_len, u8, sizeof(u8), &u8_len);
    CHECK(st == AGNI_JNI_OK, label);
    CHECK(u8_len == expected_len, label);
    if (expected_len > 0)
    {
        CHECK(memcmp(u8, expected_u8, expected_len) == 0, label);
    }

    uint16_t back[128];
    size_t back_len = 0;
    st = agni_jni_utf8_to_utf16_strict(u8, u8_len, back, 128, &back_len);
    CHECK(st == AGNI_JNI_OK, label);
    CHECK(back_len == u16_len, label);
    if (u16_len > 0)
    {
        CHECK(memcmp(back, u16, u16_len * sizeof(uint16_t)) == 0, label);
    }
}

static void test_unicode_corpus(void)
{
    // Zero-length
    check_roundtrip_strict(NULL, 0, NULL, 0, "empty");

    // Embedded NUL (must encode as 0x00, NOT Modified UTF-8 0xC0 0x80)
    const uint16_t nul_u16[] = {'A', 0x0000, 'B', 0x0000, 0x0000};
    const uint8_t nul_u8[] = {'A', 0x00, 'B', 0x00, 0x00};
    check_roundtrip_strict(nul_u16, 5, nul_u8, 5, "embedded NUL");

    // 2-byte UTF-8: e-acute (U+00E9), Arabic Jeem (U+062C)
    const uint16_t b2_u16[] = {0x00E9, 0x062C};
    const uint8_t b2_u8[] = {0xC3, 0xA9, 0xD8, 0xAC};
    check_roundtrip_strict(b2_u16, 2, b2_u8, 4, "2-byte UTF-8");

    // 3-byte UTF-8: CJK (U+4E2D), Devanagari Ka (U+0915), BMP boundaries (U+D7FF, U+E000, U+FFFF)
    const uint16_t b3_u16[] = {0x4E2D, 0x0915, 0xD7FF, 0xE000, 0xFFFF};
    const uint8_t b3_u8[] = {0xE4, 0xB8, 0xAD, 0xE0, 0xA4, 0x95, 0xED, 0x9F, 0xBF, 0xEE, 0x80, 0x80, 0xEF, 0xBF, 0xBF};
    check_roundtrip_strict(b3_u16, 5, b3_u8, 15, "3-byte UTF-8");

    // Supplementary: U+10000, U+1F600 (grinning face), U+10FFFF
    const uint16_t sup_u16[] = {0xD800, 0xDC00, 0xD83D, 0xDE00, 0xDBFF, 0xDFFF};
    const uint8_t sup_u8[] = {0xF0, 0x90, 0x80, 0x80, 0xF0, 0x9F, 0x98, 0x80, 0xF4, 0x8F, 0xBF, 0xBF};
    check_roundtrip_strict(sup_u16, 6, sup_u8, 12, "supplementary UTF-8");

    // Unpaired surrogates: REJECT in strict, round-trip in IME WTF-8
    const uint16_t lone_hi[] = {'X', 0xD800, 'Y'};
    const uint16_t lone_lo[] = {'X', 0xDC00, 'Y'};
    const uint16_t rev_pair[] = {0xDC00, 0xD800};
    uint8_t out_u8[32];
    size_t out_len = 0;

    CHECK(agni_jni_utf16_to_utf8_strict(lone_hi, 3, out_u8, sizeof(out_u8), &out_len) == AGNI_JNI_ERR_INVALID_UTF,
          "strict reject lone high");
    CHECK(agni_jni_utf16_to_utf8_strict(lone_lo, 3, out_u8, sizeof(out_u8), &out_len) == AGNI_JNI_ERR_INVALID_UTF,
          "strict reject lone low");
    CHECK(agni_jni_utf16_to_utf8_strict(rev_pair, 2, out_u8, sizeof(out_u8), &out_len) == AGNI_JNI_ERR_INVALID_UTF,
          "strict reject reversed pair");

    // IME WTF-8 accepts and round-trips lone high & reversed pair
    uint16_t ime_back[16];
    size_t ime_back_len = 0;
    CHECK(agni_jni_utf16_to_utf8_ime(lone_hi, 3, out_u8, sizeof(out_u8), &out_len) == AGNI_JNI_OK,
          "ime encode lone high");
    CHECK(out_len == 5, "ime lone high len == 5");
    CHECK(agni_jni_utf8_to_utf16_ime(out_u8, out_len, ime_back, 16, &ime_back_len) == AGNI_JNI_OK,
          "ime decode lone high");
    CHECK(ime_back_len == 3 && memcmp(ime_back, lone_hi, sizeof(lone_hi)) == 0, "ime roundtrip lone high");

    // Invalid UTF-8 sequences rejected
    const uint8_t mutf8_nul[] = {0xC0, 0x80};
    const uint8_t overlong_3[] = {0xE0, 0x80, 0xAF};
    const uint8_t overlong_4[] = {0xF0, 0x80, 0x80, 0xAF};
    const uint8_t above_max[] = {0xF4, 0x90, 0x80, 0x80};
    const uint8_t truncated[] = {0xF0, 0x9F, 0x98};
    const uint8_t stray_cont[] = {0x80};
    const uint8_t wtf8_paired[] = {0xED, 0xA0, 0x80, 0xED, 0xB0, 0x80};
    CHECK(agni_jni_utf8_to_utf16_strict(mutf8_nul, 2, ime_back, 16, &ime_back_len) == AGNI_JNI_ERR_INVALID_UTF,
          "reject MUTF-8 nul strict");
    CHECK(agni_jni_utf8_to_utf16_ime(mutf8_nul, 2, ime_back, 16, &ime_back_len) == AGNI_JNI_ERR_INVALID_UTF,
          "reject MUTF-8 nul ime");
    CHECK(agni_jni_utf8_to_utf16_strict(overlong_3, 3, ime_back, 16, &ime_back_len) == AGNI_JNI_ERR_INVALID_UTF,
          "reject overlong 3");
    CHECK(agni_jni_utf8_to_utf16_strict(overlong_4, 4, ime_back, 16, &ime_back_len) == AGNI_JNI_ERR_INVALID_UTF,
          "reject overlong 4");
    CHECK(agni_jni_utf8_to_utf16_strict(above_max, 4, ime_back, 16, &ime_back_len) == AGNI_JNI_ERR_INVALID_UTF,
          "reject > U+10FFFF");
    CHECK(agni_jni_utf8_to_utf16_strict(truncated, 3, ime_back, 16, &ime_back_len) == AGNI_JNI_ERR_INVALID_UTF,
          "reject truncated");
    CHECK(agni_jni_utf8_to_utf16_strict(stray_cont, 1, ime_back, 16, &ime_back_len) == AGNI_JNI_ERR_INVALID_UTF,
          "reject stray cont");
    CHECK(agni_jni_utf8_to_utf16_ime(wtf8_paired, 6, ime_back, 16, &ime_back_len) == AGNI_JNI_ERR_INVALID_UTF,
          "reject paired WTF-8");

    // Truncated output buffer returns OVERFLOW with exact required length
    uint8_t tiny[2];
    size_t req = 0;
    CHECK(agni_jni_utf16_to_utf8_strict(sup_u16, 6, tiny, sizeof(tiny), &req) == AGNI_JNI_ERR_OVERFLOW,
          "overflow on tiny buf");
    CHECK(req == 12, "exact required len reported on overflow");
}

// ---------------------------------------------------------------------------
// 3. Opaque generation-tagged session tokens
// ---------------------------------------------------------------------------
static _Atomic(int) g_destroy_count = 0;
static void session_destroy(void* payload)
{
    (void)payload;
    atomic_fetch_add(&g_destroy_count, 1);
}

static void test_sessions(void)
{
    atomic_store(&g_destroy_count, 0);
    AgniJniSessionTable* table = NULL;
    CHECK(agni_jni_session_table_create(2, 0xCAFEBABE12345678ULL, &table) == AGNI_JNI_OK, "create session table");

    int dummy1 = 42, dummy2 = 99, dummy3 = 7;
    jlong tok1 = 0, tok2 = 0, tok3 = 0;
    CHECK(agni_jni_session_create(table, 1, &dummy1, session_destroy, &tok1) == AGNI_JNI_OK, "create tok1");
    CHECK(tok1 != 0 && tok1 != (jlong)(uintptr_t)&dummy1, "tok1 opaque, not raw ptr");
    CHECK(agni_jni_session_create(table, 2, &dummy2, session_destroy, &tok2) == AGNI_JNI_OK, "create tok2");
    CHECK(agni_jni_session_create(table, 1, &dummy3, session_destroy, &tok3) == AGNI_JNI_ERR_BUSY,
          "table full -> BUSY");

    // Wrong kind rejected
    void* out = NULL;
    CHECK(agni_jni_session_borrow(table, tok1, 2, &out) == AGNI_JNI_ERR_WRONG_SESSION, "wrong session kind");
    // Forged token rejected (bit flip)
    CHECK(agni_jni_session_borrow(table, tok1 ^ 1LL, 1, &out) == AGNI_JNI_ERR_STALE_TOKEN, "forged token");
    CHECK(agni_jni_session_borrow(table, 0, 1, &out) == AGNI_JNI_ERR_STALE_TOKEN, "zero token");

    // Valid borrow + deferred destroy on close
    CHECK(agni_jni_session_borrow(table, tok1, 1, &out) == AGNI_JNI_OK && out == &dummy1, "borrow tok1");
    CHECK(agni_jni_session_close(table, tok1, 1) == AGNI_JNI_OK, "close tok1 while borrowed");
    CHECK(atomic_load(&g_destroy_count) == 0, "destroy deferred until release_borrow");
    CHECK(agni_jni_session_borrow(table, tok1, 1, &out) == AGNI_JNI_ERR_CLOSED_SESSION, "closing blocks new borrow");
    agni_jni_session_release_borrow(table, tok1);
    CHECK(atomic_load(&g_destroy_count) == 1, "destroy fired exactly once after release");

    // Reuse slot: new token has bumped generation; old token MUST remain rejected
    jlong tok1_new = 0;
    CHECK(agni_jni_session_create(table, 1, &dummy3, session_destroy, &tok1_new) == AGNI_JNI_OK, "reuse slot");
    CHECK(tok1_new != tok1, "generation bumped on reuse");
    CHECK(agni_jni_session_borrow(table, tok1, 1, &out) == AGNI_JNI_ERR_STALE_TOKEN,
          "stale token rejected after reuse");
    CHECK(agni_jni_session_borrow(table, tok1_new, 1, &out) == AGNI_JNI_OK && out == &dummy3, "new token valid");
    agni_jni_session_release_borrow(table, tok1_new);

    agni_jni_session_table_destroy(table);
    CHECK(atomic_load(&g_destroy_count) == 3, "table_destroy cleans up remaining 2 sessions");
}

// ---------------------------------------------------------------------------
// 4. Async tracker + A4-06 concurrency/race tests
// ---------------------------------------------------------------------------
typedef struct RacePayload
{
    _Atomic(int) release_count;
    _Atomic(int) callback_count;
} RacePayload;

static void race_release(void* p)
{
    RacePayload* rp = (RacePayload*)p;
    atomic_fetch_add(&rp->release_count, 1);
}

static void race_callback(uint64_t req_id, jlong tok, AgniJniAsyncState st, AgniJniStatus status, void* p, void* ctx)
{
    (void)req_id;
    (void)tok;
    (void)st;
    (void)status;
    (void)ctx;
    RacePayload* rp = (RacePayload*)p;
    atomic_fetch_add(&rp->callback_count, 1);
    atomic_fetch_add(&rp->release_count, 1);
}

typedef struct WorkerArgs
{
    AgniJniAsyncTracker* tracker;
    uint64_t req_id;
    uint32_t gen;
    RacePayload* payload;
    _Atomic(int) released_flag;
} WorkerArgs;

#if defined(_WIN32)
static DWORD WINAPI worker_thread_fn(LPVOID arg)
{
#else
static void* worker_thread_fn(void* arg)
{
#endif
    WorkerArgs* wa = (WorkerArgs*)arg;
    bool rel = false;
    (void)agni_jni_async_finish(wa->tracker, wa->req_id, wa->gen, AGNI_JNI_ASYNC_COMPLETED, AGNI_JNI_OK, wa->payload,
                                false, &rel);
    atomic_store(&wa->released_flag, rel ? 1 : 0);
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

typedef struct AffinityArgs
{
    AgniJniAsyncTracker* tracker;
    uint64_t req_id;
    uint32_t gen;
    RacePayload* payload;
    AgniJniStatus result;
} AffinityArgs;

#if defined(_WIN32)
static DWORD WINAPI affinity_thread_fn(LPVOID arg)
{
#else
static void* affinity_thread_fn(void* arg)
{
#endif
    AffinityArgs* aa = (AffinityArgs*)arg;
    bool rel = false;
    aa->result = agni_jni_async_finish(aa->tracker, aa->req_id, aa->gen, AGNI_JNI_ASYNC_COMPLETED, AGNI_JNI_OK,
                                       aa->payload, true, &rel);
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

static void test_async_and_races(void)
{
    const uint64_t main_tid = agni_jni_current_thread_id();
    AgniJniAsyncTracker* tr = NULL;
    CHECK(agni_jni_async_tracker_create(4, main_tid, &tr) == AGNI_JNI_OK, "create async tracker");

    // Queue bound -> BUSY
    uint64_t ids[5] = {0};
    for (int i = 0; i < 4; ++i)
    {
        CHECK(agni_jni_async_submit(tr, 100, 1, race_callback, NULL, race_release, &ids[i]) == AGNI_JNI_OK,
              "submit fits");
    }
    CHECK(agni_jni_async_submit(tr, 100, 1, race_callback, NULL, race_release, &ids[4]) == AGNI_JNI_ERR_BUSY,
          "queue full -> BUSY");

    // Cancel session cancels all 4
    CHECK(agni_jni_async_cancel_session(tr, 100, 1) == 4, "cancel_session cancels 4");
    for (int i = 0; i < 4; ++i)
    {
        RacePayload p;
        atomic_init(&p.release_count, 0);
        atomic_init(&p.callback_count, 0);
        bool released = false;
        AgniJniStatus st =
            agni_jni_async_finish(tr, ids[i], 1, AGNI_JNI_ASYNC_COMPLETED, AGNI_JNI_OK, &p, true, &released);
        CHECK(st == AGNI_JNI_ERR_CANCELLED, "late finish returns CANCELLED");
        CHECK(released == true && atomic_load(&p.release_count) == 1 && atomic_load(&p.callback_count) == 0,
              "single release, zero callback");
    }
    CHECK(agni_jni_async_in_flight_count(tr) == 0, "in-flight drained to 0");

    // Thread affinity check from real worker thread
    uint64_t aff_id = 0;
    CHECK(agni_jni_async_submit(tr, 200, 1, race_callback, NULL, race_release, &aff_id) == AGNI_JNI_OK,
          "submit affinity test");
    RacePayload aff_payload;
    atomic_init(&aff_payload.release_count, 0);
    atomic_init(&aff_payload.callback_count, 0);
    AffinityArgs aa = {tr, aff_id, 1, &aff_payload, AGNI_JNI_OK};
#if defined(_WIN32)
    HANDLE ath = CreateThread(NULL, 0, affinity_thread_fn, &aa, 0, NULL);
    CHECK(ath != NULL, "CreateThread affinity");
    WaitForSingleObject(ath, INFINITE);
    CloseHandle(ath);
#else
    pthread_t ath;
    CHECK(pthread_create(&ath, NULL, affinity_thread_fn, &aa) == 0, "pthread_create affinity");
    pthread_join(ath, NULL);
#endif
    CHECK(aa.result == AGNI_JNI_ERR_THREAD_AFFINITY, "off-thread finish rejected with THREAD_AFFINITY");
    CHECK(atomic_load(&aff_payload.release_count) == 0, "payload untouched on THREAD_AFFINITY");
    CHECK(agni_jni_async_cancel(tr, aff_id) == AGNI_JNI_OK, "cancel aff_id");
    bool aff_rel = false;
    (void)agni_jni_async_finish(tr, aff_id, 1, AGNI_JNI_ASYNC_COMPLETED, AGNI_JNI_OK, &aff_payload, true, &aff_rel);
    CHECK(aff_rel && atomic_load(&aff_payload.release_count) == 1, "aff_payload released");

    // A4-06 concurrency race: 2,000 iterations of worker finish vs main cancel
    for (int iter = 0; iter < 2000; ++iter)
    {
        RacePayload p;
        atomic_init(&p.release_count, 0);
        atomic_init(&p.callback_count, 0);
        uint64_t rid = 0;
        CHECK(agni_jni_async_submit(tr, 300, 7, race_callback, NULL, race_release, &rid) == AGNI_JNI_OK, "race submit");

        WorkerArgs wa;
        wa.tracker = tr;
        wa.req_id = rid;
        wa.gen = 7;
        wa.payload = &p;
        atomic_init(&wa.released_flag, 0);

#if defined(_WIN32)
        HANDLE th = CreateThread(NULL, 0, worker_thread_fn, &wa, 0, NULL);
        CHECK(th != NULL, "CreateThread");
        (void)agni_jni_async_cancel(tr, rid);
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
#else
        pthread_t th;
        CHECK(pthread_create(&th, NULL, worker_thread_fn, &wa) == 0, "pthread_create");
        (void)agni_jni_async_cancel(tr, rid);
        pthread_join(th, NULL);
#endif
        CHECK(atomic_load(&p.release_count) == 1, "exactly one payload release in race");
        CHECK(atomic_load(&p.callback_count) <= 1, "at most one callback in race");
    }

    agni_jni_async_tracker_destroy(tr);
}

int main(void)
{
    test_scalars();
    test_unicode_corpus();
    test_sessions();
    test_async_and_races();
    if (g_failures > 0)
    {
        fprintf(stderr, "A4_BRIDGE_UNIT: FAIL (%d failures)\n", g_failures);
        return 1;
    }
    printf("A4_BRIDGE_UNIT: PASS\n");
    return 0;
}
