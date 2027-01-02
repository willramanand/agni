// Phase A2 runtime verification fixture & harness (A2-02..A2-07).
// Compiles & links cleanly as an Android API-28 PIC shared library (-shared -Wl,-z,defs)
// AND as a standalone runnable executable on Android/Linux targets.

#if !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "../../runtime/android_runtime.h"

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <unistd.h>

extern int agni_rt_os_random(unsigned char* out, size_t len);

#define A2_CHECK(cond, msg)                                                                                            \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            fprintf(stderr, "A2 FAIL: %s (line %d)\n", (msg), __LINE__);                                               \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

typedef struct DiagCapture
{
    int calls;
    int last_level;
    char last_tag[64];
    char last_msg[AGNI_ANDROID_LOG_MAX_BYTES];
} DiagCapture;

static void capture_sink(int level, const char* tag, const char* msg, void* user)
{
    DiagCapture* c = (DiagCapture*)user;
    c->calls += 1;
    c->last_level = level;
    strncpy(c->last_tag, tag ? tag : "", sizeof(c->last_tag) - 1u);
    strncpy(c->last_msg, msg ? msg : "", sizeof(c->last_msg) - 1u);
}

static int test_page_and_alloc(void)
{
    const size_t sys_page = (size_t)sysconf(_SC_PAGESIZE);
    const size_t rt_page = agni_android_page_size();
    A2_CHECK(sys_page > 0, "sysconf(_SC_PAGESIZE) > 0");
    A2_CHECK(rt_page == sys_page, "runtime page size matches sysconf(_SC_PAGESIZE)");
    A2_CHECK((rt_page & (rt_page - 1u)) == 0, "runtime page size is power of two");
    A2_CHECK(agni_android_alloc_align() >= 8u, "alloc alignment sane");
    A2_CHECK(agni_android_elf_segment_align() == 16384u, "ELF segment alignment policy is 16 KB");

    size_t rounded = 0;
    A2_CHECK(agni_android_round_up_to_granularity(1u, 4096u, &rounded) == 0 && rounded == 4096u, "4 KB round-up");
    A2_CHECK(agni_android_round_up_to_granularity(4097u, 4096u, &rounded) == 0 && rounded == 8192u,
             "4 KB multi-page round-up");
    A2_CHECK(agni_android_round_up_to_granularity(1u, 16384u, &rounded) == 0 && rounded == 16384u, "16 KB round-up");
    A2_CHECK(agni_android_round_up_to_granularity(16385u, 16384u, &rounded) == 0 && rounded == 32768u,
             "16 KB multi-page round-up");
    A2_CHECK(agni_android_round_up_to_granularity(1u, 65536u, &rounded) == 0 && rounded == 65536u, "64 KB round-up");
    A2_CHECK(agni_android_round_up_to_granularity(SIZE_MAX, 16384u, &rounded) == -EOVERFLOW,
             "round-up overflow rejected");
    A2_CHECK(agni_android_round_up_to_granularity(10u, 3000u, &rounded) == -EINVAL, "non-pow2 granularity rejected");

    const size_t aligns[] = {16u, 64u, 4096u, 16384u};
    for (size_t i = 0; i < sizeof(aligns) / sizeof(aligns[0]); ++i)
    {
        void* p = agni_android_aligned_alloc(123u, aligns[i]);
        A2_CHECK(p != NULL, "aligned alloc succeeded");
        A2_CHECK(((uintptr_t)p & (aligns[i] - 1u)) == 0, "aligned pointer honors alignment");
        memset(p, 0x5A, 123u);
        agni_android_aligned_free(p);
    }

    size_t mapped_len = 0;
    unsigned char* m = (unsigned char*)agni_android_map_pages(1u, PROT_READ | PROT_WRITE, &mapped_len);
    A2_CHECK(m != NULL && mapped_len == rt_page, "map_pages rounds to live page size");
    m[0] = 0xAB;
    A2_CHECK(agni_android_protect_pages(m, mapped_len, PROT_READ) == 0, "protect_pages PROT_READ");
    A2_CHECK(m[0] == 0xAB, "readable after protect_pages");
    A2_CHECK(agni_android_unmap_pages(m, mapped_len) == 0, "unmap_pages ok");

    AgniAndroidGuardedRegion g;
    A2_CHECK(agni_android_map_guarded(500u, &g) == 0, "map_guarded ok");
    A2_CHECK(g.page_size == rt_page, "guarded page_size matches live page size");
    A2_CHECK(g.payload_len == rt_page, "guarded payload_len rounded to live page size");
    A2_CHECK(g.total_len == 3u * rt_page, "guarded total has leading & trailing guard pages");
    ((unsigned char*)g.payload)[0] = 0x42;
    A2_CHECK(agni_android_unmap_guarded(&g) == 0, "unmap_guarded ok");
    return 0;
}

typedef struct WorkCtx
{
    uint32_t* done;
    uint32_t* tls_dtors;
    uint64_t session;
} WorkCtx;

static void tls_dtor_inc(void* data)
{
    uint32_t* counter = (uint32_t*)data;
    __atomic_fetch_add(counter, 1u, __ATOMIC_SEQ_CST);
}

static void work_task(void* raw)
{
    WorkCtx* w = (WorkCtx*)raw;
    if (agni_android_tls_get_slot() == NULL)
    {
        (void)agni_android_tls_register_slot(w->session, w->tls_dtors, tls_dtor_inc);
    }
    __atomic_fetch_add(w->done, 1u, __ATOMIC_SEQ_CST);
}

static int test_threads_and_pool(void)
{
    A2_CHECK(agni_android_online_cpus() >= 1u, "online_cpus >= 1");
    A2_CHECK(agni_android_min_thread_stack() >= agni_android_page_size(), "min_thread_stack sane");
    A2_CHECK(agni_android_thread_id() != 0u, "thread_id nonzero");

    uint32_t done = 0;
    uint32_t tls_dtors = 0;
    WorkCtx ctx = {&done, &tls_dtors, 1u};
    int err = 0;
    AgniAndroidWorkerPool* pool = agni_android_pool_create(3u, 64u, 0u, &err);
    A2_CHECK(pool != NULL && err == 0, "pool_create ok");

    for (uint32_t i = 0; i < 64u; ++i)
    {
        A2_CHECK(agni_android_pool_submit(pool, work_task, &ctx) == 0, "pool_submit ok");
    }
    A2_CHECK(agni_android_pool_destroy(pool) == 0, "pool_destroy ok");
    A2_CHECK(__atomic_load_n(&done, __ATOMIC_SEQ_CST) == 64u, "all 64 tasks completed");
    A2_CHECK(agni_android_tls_live_count() == 0u, "zero live TLS slots after worker join");
    return 0;
}

static int test_clocks_and_reactor(void)
{
    uint64_t t0 = 0, t1 = 0, rt = 0, dl = 0;
    A2_CHECK(agni_android_clock_monotonic_ns(&t0) == 0, "monotonic clock t0");
    A2_CHECK(agni_android_clock_monotonic_ns(&t1) == 0, "monotonic clock t1");
    A2_CHECK(t1 >= t0, "monotonic clock non-decreasing");
    A2_CHECK(agni_android_clock_realtime_ns(&rt) == 0 && rt > 0u, "realtime clock nonzero");
    A2_CHECK(agni_android_deadline_after_ns(UINT64_MAX, &dl) == 0 && dl == UINT64_MAX, "deadline overflow clamps");

    int err = 0;
    AgniAndroidReactor* r = agni_android_reactor_create(&err);
    A2_CHECK(r != NULL && err == 0, "reactor_create ok");
    A2_CHECK(agni_android_reactor_live_count() == 1u, "live reactor count == 1");
    A2_CHECK(agni_android_reactor_wake(r) == 0, "reactor_wake ok");

    uint64_t tokens[4] = {0};
    uint32_t events[4] = {0};
    int woken = 0, timer_fired = 0;
    A2_CHECK(agni_android_deadline_after_ns(50000000ULL, &dl) == 0, "deadline 50ms");
    int n = agni_android_reactor_wait(r, dl, tokens, events, 4, &woken, &timer_fired);
    A2_CHECK(n >= 0 && woken == 1, "reactor wake observed");

    A2_CHECK(agni_android_reactor_arm_timer_ns(r, 5000000ULL) == 0, "arm timer 5ms");
    woken = 0;
    timer_fired = 0;
    A2_CHECK(agni_android_deadline_after_ns(500000000ULL, &dl) == 0, "deadline 500ms");
    n = agni_android_reactor_wait(r, dl, tokens, events, 4, &woken, &timer_fired);
    A2_CHECK(n >= 0 && timer_fired == 1, "reactor timerfd fired");

    A2_CHECK(agni_android_reactor_close(r) == 0, "reactor_close ok");
    A2_CHECK(agni_android_reactor_live_count() == 0u, "zero live reactors after close");
    return 0;
}

typedef struct CleanupLog
{
    int order[4];
    int count;
} CleanupLog;

static void log_cleanup_1(void* p)
{
    CleanupLog* c = (CleanupLog*)p;
    c->order[c->count++] = 1;
}
static void log_cleanup_2(void* p)
{
    CleanupLog* c = (CleanupLog*)p;
    c->order[c->count++] = 2;
}

static int test_sessions(void)
{
    CleanupLog log;
    memset(&log, 0, sizeof(log));
    uint64_t h = 0;
    A2_CHECK(agni_android_session_create(AGNI_ANDROID_SESSION_KIND_CORE, &h) == 0 && h != 0, "session_create ok");
    int state = -1;
    A2_CHECK(agni_android_session_validate(h, AGNI_ANDROID_SESSION_KIND_CORE, &state) == 0 &&
                 state == AGNI_ANDROID_SESSION_ACTIVE,
             "session active");
    A2_CHECK(agni_android_session_validate(h, 99u, &state) == -EINVAL, "wrong kind rejected");
    A2_CHECK(agni_android_session_suspend(h) == 0, "suspend ok");
    A2_CHECK(agni_android_session_validate(h, AGNI_ANDROID_SESSION_KIND_CORE, &state) == 0 &&
                 state == AGNI_ANDROID_SESSION_SUSPENDED,
             "state suspended");
    A2_CHECK(agni_android_session_resume(h) == 0, "resume ok");
    A2_CHECK(agni_android_session_add_cleanup(h, log_cleanup_1, &log) == 0, "add cleanup 1");
    A2_CHECK(agni_android_session_add_cleanup(h, log_cleanup_2, &log) == 0, "add cleanup 2");
    A2_CHECK(agni_android_session_destroy(h) == 0, "destroy ok");
    A2_CHECK(log.count == 2 && log.order[0] == 2 && log.order[1] == 1, "LIFO cleanup order");
    A2_CHECK(agni_android_session_destroy(h) == 0, "idempotent double destroy");
    A2_CHECK(agni_android_session_validate(h, AGNI_ANDROID_SESSION_KIND_CORE, &state) == -ESTALE,
             "stale handle rejected");

    // 50 clean create/destroy cycles -> zero leaked resources.
    for (int i = 0; i < 50; ++i)
    {
        uint64_t s = 0;
        A2_CHECK(agni_android_session_create(AGNI_ANDROID_SESSION_KIND_CORE, &s) == 0, "cycle create");
        A2_CHECK(agni_android_session_destroy(s) == 0, "cycle destroy");
    }
    AgniAndroidSessionStats stats;
    agni_android_session_get_stats(&stats);
    A2_CHECK(stats.live_sessions == 0u && stats.live_cleanups == 0u && stats.live_reactors == 0u &&
                 stats.live_tls_slots == 0u,
             "zero leaked session resources");
    return 0;
}

static int test_log_random_and_unsupported(void)
{
    DiagCapture cap;
    memset(&cap, 0, sizeof(cap));
    agni_android_set_diag_sink(capture_sink, &cap);

    char huge[2048];
    memset(huge, 'X', sizeof(huge) - 1u);
    huge[sizeof(huge) - 1u] = '\0';
    int n = agni_android_log_write(AGNI_ANDROID_LOG_INFO, "a2-test", huge);
    A2_CHECK(n == (int)(AGNI_ANDROID_LOG_MAX_BYTES - 1u), "log message bounded");
    A2_CHECK(strstr(cap.last_msg, "...") != NULL, "truncated log has ellipsis");

    agni_android_log_sensitive(AGNI_ANDROID_LOG_WARN, "a2-test", "SECRET_TOKEN_VALUE");
#if defined(NDEBUG) && !defined(AGNI_ANDROID_DEV_DIAG)
    A2_CHECK(strcmp(cap.last_msg, "[REDACTED]") == 0, "release redacts sensitive log");
#else
    A2_CHECK(strcmp(cap.last_msg, "SECRET_TOKEN_VALUE") == 0, "dev preserves sensitive log");
#endif
    agni_android_set_diag_sink(NULL, NULL);

    uint8_t id[64];
    size_t id_len = agni_android_build_id(id, sizeof(id));
    A2_CHECK(id_len > 0u, "ELF build-id present");

    A2_CHECK(agni_android_desktop_spawn_unsupported() == -ENOSYS, "desktop spawn returns -ENOSYS");

    // OS CSPRNG tests.
    A2_CHECK(agni_rt_os_random(NULL, 0u) == 0, "os_random zero len ok");
    A2_CHECK(agni_rt_os_random(NULL, 16u) == -1, "os_random null nonzero fails");
    unsigned char buf[64];
    memset(buf, 0, sizeof(buf));
    A2_CHECK(agni_rt_os_random(buf, sizeof(buf)) == 0, "os_random 64 bytes ok");
    int any_nonzero = 0;
    for (size_t i = 0; i < sizeof(buf); ++i)
    {
        if (buf[i] != 0)
        {
            any_nonzero = 1;
            break;
        }
    }
    A2_CHECK(any_nonzero == 1, "os_random returned non-zero entropy");
    return 0;
}

int agni_a2_run_all_tests(void)
{
    int rc = 0;
    rc |= test_page_and_alloc();
    rc |= test_threads_and_pool();
    rc |= test_clocks_and_reactor();
    rc |= test_sessions();
    rc |= test_log_random_and_unsupported();
    return rc;
}

#if defined(AGNI_A2_TEST_MAIN)
int main(int argc, char** argv)
{
    if (argc == 2 && strcmp(argv[1], "--test-fatal") == 0)
    {
        agni_android_log_panic_bridge("a2-intentional-fatal", "tests/android/a2_runtime_tests.c", 1u, 1u);
        abort();
    }
    const int rc = agni_a2_run_all_tests();
    if (rc == 0)
    {
        printf("A2_RUNTIME_TESTS: PASS\n");
    }
    return rc;
}
#endif
