// Agni Android Bionic runtime: threads, TLS teardown & bounded worker pool (A2-04).
// Uses NDK pthreads exclusively; zero CPU-affinity or desktop stack-size assumptions.

#include "android_runtime.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef struct AgniAndroidWorkItem
{
    AgniAndroidWorkFn fn;
    void* ctx;
} AgniAndroidWorkItem;

struct AgniAndroidWorkerPool
{
    pthread_mutex_t mu;
    pthread_cond_t not_empty;
    pthread_cond_t drained;
    pthread_t* threads;
    AgniAndroidWorkItem* queue;
    uint32_t worker_count;
    uint32_t queue_cap;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint32_t active;
    uint32_t peak_active;
    int shutting_down;
    uint64_t submitted;
    uint64_t completed;
    uint64_t rejected;
};

typedef struct AgniTlsRecord
{
    uint64_t session_handle;
    void* data;
    void (*dtor)(void*);
} AgniTlsRecord;

static pthread_once_t g_tls_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_tls_key;
static int g_tls_ready = 0;
static uint32_t g_live_tls_slots = 0;

static void tls_destructor(void* raw)
{
    AgniTlsRecord* rec = (AgniTlsRecord*)raw;
    if (rec == NULL)
    {
        return;
    }
    if (rec->dtor != NULL)
    {
        rec->dtor(rec->data);
    }
    free(rec);
    __atomic_fetch_sub(&g_live_tls_slots, 1u, __ATOMIC_SEQ_CST);
}

static void tls_init(void)
{
    if (pthread_key_create(&g_tls_key, tls_destructor) == 0)
    {
        g_tls_ready = 1;
    }
}

uint64_t agni_android_thread_id(void)
{
#if defined(__ANDROID__)
    return (uint64_t)(long)gettid();
#elif defined(SYS_gettid)
    return (uint64_t)syscall(SYS_gettid);
#else
    return (uint64_t)(uintptr_t)pthread_self();
#endif
}

int agni_android_is_main_thread(void)
{
    return (uint64_t)getpid() == agni_android_thread_id() ? 1 : 0;
}

int agni_android_set_thread_name(const char* name)
{
    if (name == NULL)
    {
        return -EINVAL;
    }
    char buf[16];
    size_t i = 0;
    while (i < 15u && name[i] != '\0')
    {
        buf[i] = name[i];
        ++i;
    }
    buf[i] = '\0';
    const int rc = pthread_setname_np(pthread_self(), buf);
    return rc == 0 ? 0 : -rc;
}

uint32_t agni_android_online_cpus(void)
{
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n <= 0)
    {
        return 1u;
    }
    if (n > 256)
    {
        return 256u;
    }
    return (uint32_t)n;
}

size_t agni_android_min_thread_stack(void)
{
    size_t page = agni_android_page_size();
    if (page == 0)
    {
        page = 16384u;
    }
    size_t min_stack = 0;
#ifdef PTHREAD_STACK_MIN
    if ((long)PTHREAD_STACK_MIN > 0)
    {
        min_stack = (size_t)PTHREAD_STACK_MIN;
    }
#endif
    const size_t floor_bytes = page * 4u;
    if (min_stack < floor_bytes)
    {
        min_stack = floor_bytes;
    }
    size_t rounded = min_stack;
    (void)agni_android_round_up_to_granularity(min_stack, page, &rounded);
    return rounded;
}

int agni_android_tls_register_slot(uint64_t session_handle, void* data, void (*dtor)(void*))
{
    pthread_once(&g_tls_once, tls_init);
    if (!g_tls_ready)
    {
        return -ENOMEM;
    }
    AgniTlsRecord* existing = (AgniTlsRecord*)pthread_getspecific(g_tls_key);
    if (existing != NULL)
    {
        existing->session_handle = session_handle;
        existing->data = data;
        existing->dtor = dtor;
        return 0;
    }
    AgniTlsRecord* rec = (AgniTlsRecord*)calloc(1, sizeof(*rec));
    if (rec == NULL)
    {
        return -ENOMEM;
    }
    rec->session_handle = session_handle;
    rec->data = data;
    rec->dtor = dtor;
    const int rc = pthread_setspecific(g_tls_key, rec);
    if (rc != 0)
    {
        free(rec);
        return -rc;
    }
    __atomic_fetch_add(&g_live_tls_slots, 1u, __ATOMIC_SEQ_CST);
    return 0;
}

void* agni_android_tls_get_slot(void)
{
    pthread_once(&g_tls_once, tls_init);
    if (!g_tls_ready)
    {
        return NULL;
    }
    AgniTlsRecord* rec = (AgniTlsRecord*)pthread_getspecific(g_tls_key);
    return rec != NULL ? rec->data : NULL;
}

uint32_t agni_android_tls_live_count(void)
{
    return __atomic_load_n(&g_live_tls_slots, __ATOMIC_SEQ_CST);
}

static void* worker_main(void* arg)
{
    AgniAndroidWorkerPool* pool = (AgniAndroidWorkerPool*)arg;
    (void)agni_android_set_thread_name("agni-worker");
    for (;;)
    {
        pthread_mutex_lock(&pool->mu);
        while (pool->count == 0 && !pool->shutting_down)
        {
            pthread_cond_wait(&pool->not_empty, &pool->mu);
        }
        if (pool->count == 0 && pool->shutting_down)
        {
            pthread_mutex_unlock(&pool->mu);
            break;
        }
        AgniAndroidWorkItem item = pool->queue[pool->head];
        pool->head = (pool->head + 1u) % pool->queue_cap;
        pool->count -= 1u;
        pool->active += 1u;
        if (pool->active > pool->peak_active)
        {
            pool->peak_active = pool->active;
        }
        pthread_mutex_unlock(&pool->mu);

        if (item.fn != NULL)
        {
            item.fn(item.ctx);
        }

        pthread_mutex_lock(&pool->mu);
        pool->active -= 1u;
        pool->completed += 1u;
        if (pool->count == 0 && pool->active == 0)
        {
            pthread_cond_broadcast(&pool->drained);
        }
        pthread_mutex_unlock(&pool->mu);
    }
    return NULL;
}

AgniAndroidWorkerPool* agni_android_pool_create(uint32_t requested_workers, uint32_t queue_capacity, size_t stack_bytes,
                                                int* err_out)
{
    if (err_out != NULL)
    {
        *err_out = 0;
    }
    if (queue_capacity == 0 || queue_capacity > 65536u)
    {
        if (err_out != NULL)
        {
            *err_out = -EINVAL;
        }
        return NULL;
    }
    uint32_t workers = requested_workers;
    if (workers == 0)
    {
        workers = agni_android_online_cpus();
    }
    if (workers > AGNI_ANDROID_MAX_WORKERS_CAP)
    {
        workers = AGNI_ANDROID_MAX_WORKERS_CAP;
    }
    if (workers == 0)
    {
        workers = 1u;
    }

    AgniAndroidWorkerPool* pool = (AgniAndroidWorkerPool*)calloc(1, sizeof(*pool));
    if (pool == NULL)
    {
        if (err_out != NULL)
        {
            *err_out = -ENOMEM;
        }
        return NULL;
    }
    pool->threads = (pthread_t*)calloc(workers, sizeof(pthread_t));
    pool->queue = (AgniAndroidWorkItem*)calloc(queue_capacity, sizeof(AgniAndroidWorkItem));
    if (pool->threads == NULL || pool->queue == NULL)
    {
        free(pool->threads);
        free(pool->queue);
        free(pool);
        if (err_out != NULL)
        {
            *err_out = -ENOMEM;
        }
        return NULL;
    }
    pool->queue_cap = queue_capacity;

    if (pthread_mutex_init(&pool->mu, NULL) != 0)
    {
        free(pool->threads);
        free(pool->queue);
        free(pool);
        if (err_out != NULL)
        {
            *err_out = -EAGAIN;
        }
        return NULL;
    }
    if (pthread_cond_init(&pool->not_empty, NULL) != 0 || pthread_cond_init(&pool->drained, NULL) != 0)
    {
        pthread_cond_destroy(&pool->not_empty);
        pthread_mutex_destroy(&pool->mu);
        free(pool->threads);
        free(pool->queue);
        free(pool);
        if (err_out != NULL)
        {
            *err_out = -EAGAIN;
        }
        return NULL;
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    const size_t min_stack = agni_android_min_thread_stack();
    size_t use_stack = stack_bytes;
    if (use_stack > 0)
    {
        if (use_stack < min_stack)
        {
            use_stack = min_stack;
        }
        const size_t page = agni_android_page_size();
        if (page > 0)
        {
            size_t rounded = use_stack;
            if (agni_android_round_up_to_granularity(use_stack, page, &rounded) == 0)
            {
                use_stack = rounded;
            }
        }
        (void)pthread_attr_setstacksize(&attr, use_stack);
    }

    int start_err = 0;
    uint32_t started = 0;
    for (uint32_t i = 0; i < workers; ++i)
    {
        const int rc = pthread_create(&pool->threads[i], &attr, worker_main, pool);
        if (rc != 0)
        {
            start_err = -rc;
            break;
        }
        started += 1u;
    }
    pthread_attr_destroy(&attr);
    pool->worker_count = started;
    if (started == 0)
    {
        pthread_cond_destroy(&pool->drained);
        pthread_cond_destroy(&pool->not_empty);
        pthread_mutex_destroy(&pool->mu);
        free(pool->threads);
        free(pool->queue);
        free(pool);
        if (err_out != NULL)
        {
            *err_out = start_err != 0 ? start_err : -EAGAIN;
        }
        return NULL;
    }
    if (start_err != 0 && err_out != NULL)
    {
        *err_out = 0; // Partial worker start still yields a valid bounded pool.
    }
    return pool;
}

int agni_android_pool_submit(AgniAndroidWorkerPool* pool, AgniAndroidWorkFn fn, void* ctx)
{
    if (pool == NULL || fn == NULL)
    {
        return -EINVAL;
    }
    pthread_mutex_lock(&pool->mu);
    if (pool->shutting_down)
    {
        pool->rejected += 1u;
        pthread_mutex_unlock(&pool->mu);
        return -ESHUTDOWN;
    }
    if (pool->count >= pool->queue_cap)
    {
        pool->rejected += 1u;
        pthread_mutex_unlock(&pool->mu);
        return -EBUSY;
    }
    pool->queue[pool->tail].fn = fn;
    pool->queue[pool->tail].ctx = ctx;
    pool->tail = (pool->tail + 1u) % pool->queue_cap;
    pool->count += 1u;
    pool->submitted += 1u;
    pthread_cond_signal(&pool->not_empty);
    pthread_mutex_unlock(&pool->mu);
    return 0;
}

void agni_android_pool_get_stats(const AgniAndroidWorkerPool* pool, AgniAndroidWorkerStats* out)
{
    if (out == NULL)
    {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (pool == NULL)
    {
        return;
    }
    AgniAndroidWorkerPool* mut = (AgniAndroidWorkerPool*)pool;
    pthread_mutex_lock(&mut->mu);
    out->submitted = mut->submitted;
    out->completed = mut->completed;
    out->rejected = mut->rejected;
    out->worker_count = mut->worker_count;
    out->queue_capacity = mut->queue_cap;
    out->active_tasks = mut->active;
    out->peak_active_tasks = mut->peak_active;
    pthread_mutex_unlock(&mut->mu);
    out->live_tls_slots = agni_android_tls_live_count();
}

int agni_android_pool_destroy(AgniAndroidWorkerPool* pool)
{
    if (pool == NULL)
    {
        return -EINVAL;
    }
    pthread_mutex_lock(&pool->mu);
    pool->shutting_down = 1;
    pthread_cond_broadcast(&pool->not_empty);
    pthread_mutex_unlock(&pool->mu);

    for (uint32_t i = 0; i < pool->worker_count; ++i)
    {
        (void)pthread_join(pool->threads[i], NULL);
    }
    pthread_cond_destroy(&pool->drained);
    pthread_cond_destroy(&pool->not_empty);
    pthread_mutex_destroy(&pool->mu);
    free(pool->threads);
    free(pool->queue);
    free(pool);
    return 0;
}
