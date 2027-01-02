// Agni Android JNI runtime bridge support library.
// Pure C11 public API compiled for Android NDK (arm64-v8a / x86_64) and host JVM tests.
//
// Design guarantees:
// - Exact-width scalar conversions with explicit overflow/range checks and bool normalization.
// - Strict UTF-16 <-> validated UTF-8 conversion preserving embedded NUL and supplementary
//   code points while rejecting unpaired surrogates (never JNI Modified UTF-8).
//   An explicit transitional WTF-8 mode is provided solely for IME composition buffers.
// - Byte-array region copies with bounded lengths (zero pinned arrays, zero critical regions
//   held across JNI calls or blocking work).
// - Direct ByteBuffer validation (directness, capacity, position/limit, offset/length,
//   alignment, endianness, synchronous lifetime scope).
// - Opaque generation-tagged session tokens (kind, slot, generation, integrity tag) — never
//   raw pointers cast to jlong.
// - Process JavaVM* holder, safe class caching, RAII-style thread attachment guard, local frame
//   push/pop wrappers, reference balance counters, and non-double-throwing pending exception checks.
// - Bounded async request tracker enforcing single atomic compare-and-transition terminal state,
//   single payload release on late completion, and main-thread callback affinity verification.

#ifndef AGNI_JNI_BRIDGE_H
#define AGNI_JNI_BRIDGE_H

#include "agni_jni_status.h"

#include <jni.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    // ---------------------------------------------------------------------------
    // 1. Exact-width scalar conversions, bool normalization, and checked arithmetic
    // ---------------------------------------------------------------------------

    static inline bool agni_jni_jboolean_to_bool(jboolean value)
    {
        return value != JNI_FALSE;
    }

    static inline jboolean agni_jni_bool_to_jboolean(bool value)
    {
        return value ? JNI_TRUE : JNI_FALSE;
    }

    AgniJniStatus agni_jni_jint_to_i8(jint value, int8_t* out);
    AgniJniStatus agni_jni_jint_to_u8(jint value, uint8_t* out);
    AgniJniStatus agni_jni_jint_to_i16(jint value, int16_t* out);
    AgniJniStatus agni_jni_jint_to_u16(jint value, uint16_t* out);
    AgniJniStatus agni_jni_jint_to_u32(jint value, uint32_t* out);
    AgniJniStatus agni_jni_u32_to_jint(uint32_t value, jint* out);
    AgniJniStatus agni_jni_jlong_to_u64(jlong value, uint64_t* out);
    AgniJniStatus agni_jni_u64_to_jlong(uint64_t value, jlong* out);
    AgniJniStatus agni_jni_jlong_to_size(jlong value, size_t* out);
    AgniJniStatus agni_jni_size_to_jint(size_t value, jint* out);
    AgniJniStatus agni_jni_size_to_jlong(size_t value, jlong* out);
    AgniJniStatus agni_jni_checked_add_i64(int64_t a, int64_t b, int64_t* out);
    AgniJniStatus agni_jni_checked_mul_i64(int64_t a, int64_t b, int64_t* out);
    AgniJniStatus agni_jni_checked_add_size(size_t a, size_t b, size_t* out);

    // ---------------------------------------------------------------------------
    // 2. Strict UTF-16 <-> validated UTF-8 (NOT Modified UTF-8) + IME WTF-8 mode
    // ---------------------------------------------------------------------------

    // Pure buffer conversions (testable without a JVM).
    // On output size estimation, pass out_utf8 == NULL / out_utf16 == NULL with cap == 0;
    // *out_len receives the exact required element count (excluding any trailing NUL).
    // When out != NULL and cap < required, returns AGNI_JNI_ERR_OVERFLOW with *out_len set.
    AgniJniStatus agni_jni_utf16_to_utf8_strict(const uint16_t* src, size_t src_len, uint8_t* out_utf8, size_t out_cap,
                                                size_t* out_len);

    AgniJniStatus agni_jni_utf8_to_utf16_strict(const uint8_t* src, size_t src_len, uint16_t* out_utf16, size_t out_cap,
                                                size_t* out_len);

    // Explicit transitional mode for IME composition buffers only: allows unpaired UTF-16
    // surrogates encoded as 3-byte WTF-8 sequences and round-trips them losslessly.
    // Never use for persistent storage, IPC, or strict Agni API boundaries.
    AgniJniStatus agni_jni_utf16_to_utf8_ime(const uint16_t* src, size_t src_len, uint8_t* out_utf8, size_t out_cap,
                                             size_t* out_len);

    AgniJniStatus agni_jni_utf8_to_utf16_ime(const uint8_t* src, size_t src_len, uint16_t* out_utf16, size_t out_cap,
                                             size_t* out_len);

    // JNI jstring helpers using GetStringLength + GetStringRegion (zero Modified UTF-8,
    // zero pinned buffers, preserves embedded NUL and supplementary code points).
    // On AGNI_JNI_OK, caller must free *out_utf8 via agni_jni_free().
    AgniJniStatus agni_jni_string_to_utf8_strict(JNIEnv* env, jstring str, size_t max_utf8_bytes, uint8_t** out_utf8,
                                                 size_t* out_len);

    AgniJniStatus agni_jni_utf8_to_string_strict(JNIEnv* env, const uint8_t* utf8, size_t utf8_len, jstring* out_str);

    AgniJniStatus agni_jni_string_to_utf8_ime(JNIEnv* env, jstring str, size_t max_utf8_bytes, uint8_t** out_utf8,
                                              size_t* out_len);

    AgniJniStatus agni_jni_utf8_to_string_ime(JNIEnv* env, const uint8_t* utf8, size_t utf8_len, jstring* out_str);

    void agni_jni_free(void* ptr);

    // ---------------------------------------------------------------------------
    // 3. Byte array region operations & bounded copies (zero pinned arrays)
    // ---------------------------------------------------------------------------

    AgniJniStatus agni_jni_read_byte_array(JNIEnv* env, jbyteArray array, size_t offset, size_t length,
                                           size_t max_bytes, uint8_t* out_buf);

    AgniJniStatus agni_jni_read_byte_array_alloc(JNIEnv* env, jbyteArray array, size_t max_bytes, uint8_t** out_buf,
                                                 size_t* out_len);

    AgniJniStatus agni_jni_write_byte_array(JNIEnv* env, jbyteArray array, size_t offset, const uint8_t* src,
                                            size_t length, size_t max_bytes);

    AgniJniStatus agni_jni_new_byte_array_copy(JNIEnv* env, const uint8_t* src, size_t length, size_t max_bytes,
                                               jbyteArray* out_array);

    // ---------------------------------------------------------------------------
    // 4. Optional direct ByteBuffer validation (synchronous lifetime only)
    // ---------------------------------------------------------------------------

    typedef enum AgniJniEndian
    {
        AGNI_JNI_ENDIAN_ANY = 0,
        AGNI_JNI_ENDIAN_LITTLE = 1,
        AGNI_JNI_ENDIAN_BIG = 2,
        AGNI_JNI_ENDIAN_NATIVE = 3
    } AgniJniEndian;

    typedef struct AgniJniDirectBufferSpec
    {
        size_t position;
        size_t limit;
        size_t offset;
        size_t length;
        size_t required_alignment; // 0 or power of 2
        AgniJniEndian required_endian;
        AgniJniEndian buffer_endian;
        bool require_writable;
        bool is_read_only;
    } AgniJniDirectBufferSpec;

    typedef struct AgniJniDirectBufferView
    {
        uint8_t* data;
        size_t length;
        size_t capacity;
        bool synchronous_only;
    } AgniJniDirectBufferView;

    AgniJniStatus agni_jni_validate_direct_buffer(JNIEnv* env, jobject buffer, const AgniJniDirectBufferSpec* spec,
                                                  AgniJniDirectBufferView* out_view);

    void agni_jni_direct_buffer_release_view(AgniJniDirectBufferView* view);

    // ---------------------------------------------------------------------------
    // 5. Opaque generation-tagged session IDs (never raw pointers as jlong)
    // ---------------------------------------------------------------------------
    // Token bit layout (uint64_t / jlong, never 0):
    //   bits  0..19 : slot       (20 bits, 0 .. capacity - 1)
    //   bits 20..47 : generation (28 bits, 1 .. 0x0FFFFFFF, tombstoned on exhaust)
    //   bits 48..55 : kind       (8 bits,  1 .. 255)
    //   bits 56..63 : tag        (8 bits,  integrity check mixed with table nonce)

#define AGNI_JNI_SESSION_INVALID ((jlong)0)
#define AGNI_JNI_SESSION_MAX_SLOTS (1u << 20)
#define AGNI_JNI_SESSION_MAX_GEN ((1u << 28) - 1u)

    typedef void (*AgniJniSessionDestroyFn)(void* payload);

    typedef struct AgniJniSessionTable AgniJniSessionTable;

    typedef struct AgniJniSessionParts
    {
        uint32_t slot;
        uint32_t generation;
        uint8_t kind;
        uint8_t tag;
    } AgniJniSessionParts;

    AgniJniStatus agni_jni_session_table_create(uint32_t capacity, uint64_t table_nonce,
                                                AgniJniSessionTable** out_table);

    void agni_jni_session_table_destroy(AgniJniSessionTable* table);

    AgniJniStatus agni_jni_session_create(AgniJniSessionTable* table, uint8_t kind, void* payload,
                                          AgniJniSessionDestroyFn destroy_fn, jlong* out_token);

    // Validates integrity tag, kind, slot bounds, generation, and ACTIVE state.
    // Increments active borrow count; caller must call agni_jni_session_release_borrow.
    AgniJniStatus agni_jni_session_borrow(AgniJniSessionTable* table, jlong token, uint8_t expected_kind,
                                          void** out_payload);

    void agni_jni_session_release_borrow(AgniJniSessionTable* table, jlong token);

    // Transitions ACTIVE -> CLOSING, preventing new borrows. Calls destroy_fn exactly once
    // once active borrows reach zero (either immediately or on the final release_borrow).
    // Retires the slot and bumps generation so stale tokens are rejected permanently.
    AgniJniStatus agni_jni_session_close(AgniJniSessionTable* table, jlong token, uint8_t expected_kind);

    bool agni_jni_session_is_alive(AgniJniSessionTable* table, jlong token, uint8_t expected_kind);

    AgniJniSessionParts agni_jni_session_decode(jlong token);
    uint32_t agni_jni_session_live_count(AgniJniSessionTable* table);

    // ---------------------------------------------------------------------------
    // 6. JavaVM* holder, class cache, thread attachment guard, local frames,
    //    reference balance counters, and pending exception checks
    // ---------------------------------------------------------------------------

    typedef struct AgniJniRefCounters
    {
        uint64_t local_frames_pushed;
        uint64_t local_frames_popped;
        uint64_t global_refs_created;
        uint64_t global_refs_deleted;
        uint64_t threads_attached;
        uint64_t threads_detached;
        uint64_t pending_exception_hits;
    } AgniJniRefCounters;

    AgniJniStatus agni_jni_set_java_vm(JavaVM* vm);
    JavaVM* agni_jni_get_java_vm(void);
    void agni_jni_clear_java_vm(JavaVM* expected_vm);

    AgniJniStatus agni_jni_get_ref_counters(AgniJniRefCounters* out_counters);
    void agni_jni_reset_ref_counters(void);

    // Caches a class as a global reference in the bridge process table.
    // Caller must pass a valid JNIEnv* and binary class name (e.g. "dev/agni/sample/Native").
    AgniJniStatus agni_jni_cache_class(JNIEnv* env, const char* key, const char* binary_class_name,
                                       jclass* out_global_class);

    jclass agni_jni_get_cached_class(const char* key);
    void agni_jni_release_cached_classes(JNIEnv* env);

    typedef struct AgniJniThreadGuard
    {
        JavaVM* vm;
        JNIEnv* env;
        bool attached_by_guard;
        bool active;
    } AgniJniThreadGuard;

    // Attaches current thread ONLY if detached. Never detaches a JVM-owned thread.
    AgniJniStatus agni_jni_thread_attach(AgniJniThreadGuard* out_guard);
    void agni_jni_thread_detach(AgniJniThreadGuard* guard);

    typedef struct AgniJniLocalFrame
    {
        JNIEnv* env;
        bool active;
    } AgniJniLocalFrame;

    AgniJniStatus agni_jni_local_frame_push(JNIEnv* env, jint capacity, AgniJniLocalFrame* out_frame);

    jobject agni_jni_local_frame_pop(AgniJniLocalFrame* frame, jobject result_ref);

    // Pending exception helpers: detect without double-throwing or blanket-clearing.
    bool agni_jni_has_pending_exception(JNIEnv* env);
    AgniJniStatus agni_jni_check_no_pending_exception(JNIEnv* env);
    // Throws a Java exception matching status ONLY if no exception is already pending.
    // Returns AGNI_JNI_ERR_PENDING_EXCEPTION if an exception was already pending (left intact).
    AgniJniStatus agni_jni_throw_status_if_clear(JNIEnv* env, AgniJniStatus status, const char* message);

    // ---------------------------------------------------------------------------
    // 7. Bounded async request tracker
    // ---------------------------------------------------------------------------
    // Enforces (session_token, session_generation, monotonic_request_id, atomic_terminal_state)
    // with single compare-and-transition: PENDING -> COMPLETED | CANCELLED | FAILED.
    // Guarantees single payload release on late completion and main-thread callback affinity.

    typedef enum AgniJniAsyncState
    {
        AGNI_JNI_ASYNC_PENDING = 0,
        AGNI_JNI_ASYNC_COMPLETED = 1,
        AGNI_JNI_ASYNC_CANCELLED = 2,
        AGNI_JNI_ASYNC_FAILED = 3
    } AgniJniAsyncState;

    typedef void (*AgniJniPayloadReleaseFn)(void* payload);
    typedef void (*AgniJniAsyncCallbackFn)(uint64_t request_id, jlong session_token, AgniJniAsyncState final_state,
                                           AgniJniStatus status, void* payload, void* user_ctx);

    typedef struct AgniJniAsyncTracker AgniJniAsyncTracker;

    AgniJniStatus agni_jni_async_tracker_create(uint32_t max_in_flight, uint64_t main_thread_id,
                                                AgniJniAsyncTracker** out_tracker);

    void agni_jni_async_tracker_destroy(AgniJniAsyncTracker* tracker);

    uint64_t agni_jni_current_thread_id(void);

    // Registers a new request; returns AGNI_JNI_ERR_BUSY if max_in_flight reached.
    AgniJniStatus agni_jni_async_submit(AgniJniAsyncTracker* tracker, jlong session_token, uint32_t session_generation,
                                        AgniJniAsyncCallbackFn callback, void* user_ctx,
                                        AgniJniPayloadReleaseFn release_fn, uint64_t* out_request_id);

    // Transitions PENDING -> CANCELLED atomically. Returns AGNI_JNI_OK if this call won,
    // or AGNI_JNI_ERR_STALE_TOKEN if already terminal/unknown.
    AgniJniStatus agni_jni_async_cancel(AgniJniAsyncTracker* tracker, uint64_t request_id);

    // Cancels every PENDING request belonging to the given (session_token, session_generation).
    uint32_t agni_jni_async_cancel_session(AgniJniAsyncTracker* tracker, jlong session_token,
                                           uint32_t session_generation);

    // Worker finishes request with payload and status.
    // If caller is NOT on main_thread_id and require_main_thread is true, returns
    // AGNI_JNI_ERR_THREAD_AFFINITY without consuming state (payload NOT released so caller
    // can dispatch to main thread — or call with require_main_thread=false for off-thread
    // cancellation release).
    // If request was already CANCELLED, releases payload EXACTLY ONCE via release_fn and
    // returns AGNI_JNI_ERR_CANCELLED without invoking callback.
    AgniJniStatus agni_jni_async_finish(AgniJniAsyncTracker* tracker, uint64_t request_id, uint32_t session_generation,
                                        AgniJniAsyncState target_state, AgniJniStatus status, void* payload,
                                        bool require_main_thread, bool* out_payload_released);

    AgniJniStatus agni_jni_async_get_state(AgniJniAsyncTracker* tracker, uint64_t request_id,
                                           AgniJniAsyncState* out_state);

    uint32_t agni_jni_async_in_flight_count(AgniJniAsyncTracker* tracker);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // AGNI_JNI_BRIDGE_H
