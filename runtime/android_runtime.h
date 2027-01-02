// Agni Android Bionic runtime shims (Phase A2: A2-01..A2-07).
// Pure C11, PIC-safe, API 28+ floor, zero C++ runtime dependency.
// Kept separate from runtime/panic.c, runtime/args.c, and runtime/crash.c so desktop and
// Linux GNU runtimes remain completely unchanged.

#ifndef AGNI_ANDROID_RUNTIME_H
#define AGNI_ANDROID_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define AGNI_ANDROID_MIN_API 28
#define AGNI_ANDROID_ELF_SEGMENT_ALIGN ((size_t)16384u)
#define AGNI_ANDROID_LOG_MAX_BYTES ((size_t)1024u)
#define AGNI_ANDROID_TRACE_MAX_FRAMES 64u
#define AGNI_ANDROID_MAX_SESSIONS 64u
#define AGNI_ANDROID_MAX_CLEANUPS 16u
#define AGNI_ANDROID_MAX_WORKERS_CAP 8u
#define AGNI_ANDROID_SESSION_KIND_CORE ((uint8_t)1u)

    // --- Page size & allocation (runtime/android_page_alloc.c) ---
    // Explicitly separates:
    //   1. Heap allocation alignment (alignof(max_align_t) on LP64 = 16).
    //   2. OS mapping granularity (queried live via sysconf(_SC_PAGESIZE); 4 KB, 16 KB, ...).
    //   3. ELF PT_LOAD segment alignment policy (AGNI_ANDROID_ELF_SEGMENT_ALIGN = 16384).
    size_t agni_android_alloc_align(void);
    size_t agni_android_page_size(void);
    size_t agni_android_elf_segment_align(void);
    int agni_android_round_up_to_granularity(size_t bytes, size_t granularity, size_t* out);

    void* agni_android_aligned_alloc(size_t size, size_t align);
    void agni_android_aligned_free(void* ptr);

    void* agni_android_map_pages(size_t bytes, int prot, size_t* mapped_len_out);
    int agni_android_protect_pages(void* addr, size_t mapped_len, int prot);
    int agni_android_unmap_pages(void* addr, size_t mapped_len);

    typedef struct AgniAndroidGuardedRegion
    {
        void* base;
        size_t total_len;
        void* payload;
        size_t payload_len;
        size_t page_size;
    } AgniAndroidGuardedRegion;

    int agni_android_map_guarded(size_t bytes, AgniAndroidGuardedRegion* out);
    int agni_android_unmap_guarded(AgniAndroidGuardedRegion* region);

    // --- Threads, TLS, bounded worker pool (runtime/android_threads.c) ---
    typedef struct AgniAndroidWorkerStats
    {
        uint64_t submitted;
        uint64_t completed;
        uint64_t rejected;
        uint32_t worker_count;
        uint32_t queue_capacity;
        uint32_t active_tasks;
        uint32_t peak_active_tasks;
        uint32_t live_tls_slots;
    } AgniAndroidWorkerStats;

    typedef void (*AgniAndroidWorkFn)(void* ctx);
    typedef struct AgniAndroidWorkerPool AgniAndroidWorkerPool;

    uint64_t agni_android_thread_id(void);
    int agni_android_is_main_thread(void);
    int agni_android_set_thread_name(const char* name);
    uint32_t agni_android_online_cpus(void);
    size_t agni_android_min_thread_stack(void);

    AgniAndroidWorkerPool* agni_android_pool_create(uint32_t requested_workers, uint32_t queue_capacity,
                                                    size_t stack_bytes, int* err_out);
    int agni_android_pool_submit(AgniAndroidWorkerPool* pool, AgniAndroidWorkFn fn, void* ctx);
    void agni_android_pool_get_stats(const AgniAndroidWorkerPool* pool, AgniAndroidWorkerStats* out);
    int agni_android_pool_destroy(AgniAndroidWorkerPool* pool);

    // TLS teardown tracking helpers for session/worker hygiene tests.
    int agni_android_tls_register_slot(uint64_t session_handle, void* data, void (*dtor)(void*));
    void* agni_android_tls_get_slot(void);
    uint32_t agni_android_tls_live_count(void);

    // --- Clocks & API-28 reactor (runtime/android_reactor.c) ---
    typedef struct AgniAndroidReactor AgniAndroidReactor;

    int agni_android_clock_monotonic_ns(uint64_t* out_ns);
    int agni_android_clock_realtime_ns(uint64_t* out_ns);
    int agni_android_deadline_after_ns(uint64_t delta_ns, uint64_t* out_deadline_ns);
    uint64_t agni_android_remaining_ns(uint64_t deadline_ns, uint64_t now_ns);

    AgniAndroidReactor* agni_android_reactor_create(int* err_out);
    int agni_android_reactor_fd(const AgniAndroidReactor* r);
    int agni_android_reactor_add(AgniAndroidReactor* r, int fd, uint32_t events, uint64_t token);
    int agni_android_reactor_mod(AgniAndroidReactor* r, int fd, uint32_t events, uint64_t token);
    int agni_android_reactor_del(AgniAndroidReactor* r, int fd);
    int agni_android_reactor_wake(AgniAndroidReactor* r);
    int agni_android_reactor_arm_timer_ns(AgniAndroidReactor* r, uint64_t delta_ns);
    int agni_android_reactor_wait(AgniAndroidReactor* r, uint64_t deadline_ns, uint64_t* out_tokens,
                                  uint32_t* out_events, int max_events, int* out_woken, int* out_timer_fired);
    int agni_android_reactor_close(AgniAndroidReactor* r);
    uint32_t agni_android_reactor_live_count(void);

    // --- Logcat & host diagnostic sink (runtime/android_log.c) ---
    enum AgniAndroidLogLevel
    {
        AGNI_ANDROID_LOG_DEBUG = 3,
        AGNI_ANDROID_LOG_INFO = 4,
        AGNI_ANDROID_LOG_WARN = 5,
        AGNI_ANDROID_LOG_ERROR = 6,
        AGNI_ANDROID_LOG_FATAL = 7,
    };

    typedef void (*AgniAndroidDiagSink)(int level, const char* tag, const char* msg, void* user);

    void agni_android_set_diag_sink(AgniAndroidDiagSink sink, void* user);
    int agni_android_log_write(int level, const char* tag, const char* msg);
    int agni_android_log_sensitive(int level, const char* tag, const char* msg);
    size_t agni_android_build_id(uint8_t* out, size_t cap);
    void agni_android_log_panic_bridge(const char* category, const char* file, uint64_t line, uint64_t col);

    // --- Explicit library lifecycle session model (runtime/android_session.c) ---
    enum AgniAndroidSessionState
    {
        AGNI_ANDROID_SESSION_UNINIT = 0,
        AGNI_ANDROID_SESSION_ACTIVE = 1,
        AGNI_ANDROID_SESSION_SUSPENDED = 2,
        AGNI_ANDROID_SESSION_CLOSING = 3,
        AGNI_ANDROID_SESSION_CLOSED = 4,
    };

    typedef void (*AgniAndroidCleanupFn)(void* ctx);

    typedef struct AgniAndroidSessionStats
    {
        uint64_t created_total;
        uint64_t destroyed_total;
        uint32_t live_sessions;
        uint32_t live_cleanups;
        uint32_t live_reactors;
        uint32_t live_tls_slots;
        int last_state;
    } AgniAndroidSessionStats;

    int agni_android_session_create(uint8_t kind, uint64_t* out_handle);
    int agni_android_session_validate(uint64_t handle, uint8_t expected_kind, int* out_state);
    int agni_android_session_add_cleanup(uint64_t handle, AgniAndroidCleanupFn fn, void* ctx);
    int agni_android_session_suspend(uint64_t handle);
    int agni_android_session_resume(uint64_t handle);
    int agni_android_session_destroy(uint64_t handle);
    void agni_android_session_get_stats(AgniAndroidSessionStats* out);

    // --- Explicit unsupported desktop surface helper (runtime/android_panic_shim.c) ---
    int agni_android_desktop_spawn_unsupported(void);
    void agni_android_install_panic_hook(void);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // AGNI_ANDROID_RUNTIME_H
