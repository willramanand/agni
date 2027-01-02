// Agni Android Bionic runtime: explicit library lifecycle session model (A2-04, A2-07).
// No process main(), no reliance on JNI_OnUnload for persistence or cleanup.
// Generation-tagged opaque handles prevent use-after-destroy and stale-handle aliasing.

#include "android_runtime.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>

typedef struct AgniCleanupEntry
{
    AgniAndroidCleanupFn fn;
    void* ctx;
} AgniCleanupEntry;

typedef struct AgniSessionSlot
{
    int in_use;
    uint8_t kind;
    uint32_t generation;
    int state;
    uint32_t cleanup_count;
    AgniCleanupEntry cleanups[AGNI_ANDROID_MAX_CLEANUPS];
} AgniSessionSlot;

static pthread_mutex_t g_session_mu = PTHREAD_MUTEX_INITIALIZER;
static AgniSessionSlot g_slots[AGNI_ANDROID_MAX_SESSIONS];
static uint64_t g_created_total = 0;
static uint64_t g_destroyed_total = 0;
static uint32_t g_live_sessions = 0;
static uint32_t g_live_cleanups = 0;
static int g_last_state = AGNI_ANDROID_SESSION_UNINIT;

static uint64_t encode_handle(uint8_t kind, uint32_t generation, uint32_t slot)
{
    return ((uint64_t)kind << 56u) | ((uint64_t)(generation & 0xFFFFFFu) << 32u) | (uint64_t)slot;
}

static void decode_handle(uint64_t handle, uint8_t* kind, uint32_t* generation, uint32_t* slot)
{
    *kind = (uint8_t)((handle >> 56u) & 0xFFu);
    *generation = (uint32_t)((handle >> 32u) & 0xFFFFFFu);
    *slot = (uint32_t)(handle & 0xFFFFFFFFu);
}

static AgniSessionSlot* lookup_locked(uint64_t handle, uint8_t expected_kind, int* err_out)
{
    if (handle == 0)
    {
        *err_out = -EINVAL;
        return NULL;
    }
    uint8_t kind = 0;
    uint32_t gen = 0;
    uint32_t slot_idx = 0;
    decode_handle(handle, &kind, &gen, &slot_idx);
    if (slot_idx >= AGNI_ANDROID_MAX_SESSIONS || gen == 0)
    {
        *err_out = -EINVAL;
        return NULL;
    }
    if (expected_kind != 0 && kind != expected_kind)
    {
        *err_out = -EINVAL;
        return NULL;
    }
    AgniSessionSlot* s = &g_slots[slot_idx];
    if (!s->in_use || s->generation != gen || s->kind != kind)
    {
        *err_out = -ESTALE;
        return NULL;
    }
    *err_out = 0;
    return s;
}

int agni_android_session_create(uint8_t kind, uint64_t* out_handle)
{
    if (kind == 0 || out_handle == NULL)
    {
        return -EINVAL;
    }
    *out_handle = 0;
    pthread_mutex_lock(&g_session_mu);
    for (uint32_t i = 0; i < AGNI_ANDROID_MAX_SESSIONS; ++i)
    {
        AgniSessionSlot* s = &g_slots[i];
        if (!s->in_use)
        {
            uint32_t next_gen = (s->generation + 1u) & 0xFFFFFFu;
            if (next_gen == 0)
            {
                next_gen = 1u;
            }
            s->in_use = 1;
            s->kind = kind;
            s->generation = next_gen;
            s->state = AGNI_ANDROID_SESSION_ACTIVE;
            s->cleanup_count = 0;
            g_created_total += 1u;
            g_live_sessions += 1u;
            g_last_state = AGNI_ANDROID_SESSION_ACTIVE;
            *out_handle = encode_handle(kind, next_gen, i);
            pthread_mutex_unlock(&g_session_mu);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_session_mu);
    return -ENOSPC;
}

int agni_android_session_validate(uint64_t handle, uint8_t expected_kind, int* out_state)
{
    pthread_mutex_lock(&g_session_mu);
    int err = 0;
    AgniSessionSlot* s = lookup_locked(handle, expected_kind, &err);
    if (s == NULL)
    {
        pthread_mutex_unlock(&g_session_mu);
        return err;
    }
    if (out_state != NULL)
    {
        *out_state = s->state;
    }
    pthread_mutex_unlock(&g_session_mu);
    return 0;
}

int agni_android_session_add_cleanup(uint64_t handle, AgniAndroidCleanupFn fn, void* ctx)
{
    if (fn == NULL)
    {
        return -EINVAL;
    }
    pthread_mutex_lock(&g_session_mu);
    int err = 0;
    AgniSessionSlot* s = lookup_locked(handle, 0, &err);
    if (s == NULL)
    {
        pthread_mutex_unlock(&g_session_mu);
        return err;
    }
    if (s->state == AGNI_ANDROID_SESSION_CLOSING || s->state == AGNI_ANDROID_SESSION_CLOSED)
    {
        pthread_mutex_unlock(&g_session_mu);
        return -ESHUTDOWN;
    }
    if (s->cleanup_count >= AGNI_ANDROID_MAX_CLEANUPS)
    {
        pthread_mutex_unlock(&g_session_mu);
        return -ENOSPC;
    }
    s->cleanups[s->cleanup_count].fn = fn;
    s->cleanups[s->cleanup_count].ctx = ctx;
    s->cleanup_count += 1u;
    g_live_cleanups += 1u;
    pthread_mutex_unlock(&g_session_mu);
    return 0;
}

int agni_android_session_suspend(uint64_t handle)
{
    pthread_mutex_lock(&g_session_mu);
    int err = 0;
    AgniSessionSlot* s = lookup_locked(handle, 0, &err);
    if (s == NULL)
    {
        pthread_mutex_unlock(&g_session_mu);
        return err;
    }
    if (s->state == AGNI_ANDROID_SESSION_ACTIVE)
    {
        s->state = AGNI_ANDROID_SESSION_SUSPENDED;
        g_last_state = AGNI_ANDROID_SESSION_SUSPENDED;
    }
    else if (s->state != AGNI_ANDROID_SESSION_SUSPENDED)
    {
        pthread_mutex_unlock(&g_session_mu);
        return -EINVAL;
    }
    pthread_mutex_unlock(&g_session_mu);
    return 0;
}

int agni_android_session_resume(uint64_t handle)
{
    pthread_mutex_lock(&g_session_mu);
    int err = 0;
    AgniSessionSlot* s = lookup_locked(handle, 0, &err);
    if (s == NULL)
    {
        pthread_mutex_unlock(&g_session_mu);
        return err;
    }
    if (s->state == AGNI_ANDROID_SESSION_SUSPENDED)
    {
        s->state = AGNI_ANDROID_SESSION_ACTIVE;
        g_last_state = AGNI_ANDROID_SESSION_ACTIVE;
    }
    else if (s->state != AGNI_ANDROID_SESSION_ACTIVE)
    {
        pthread_mutex_unlock(&g_session_mu);
        return -EINVAL;
    }
    pthread_mutex_unlock(&g_session_mu);
    return 0;
}

int agni_android_session_destroy(uint64_t handle)
{
    AgniCleanupEntry pending[AGNI_ANDROID_MAX_CLEANUPS];
    uint32_t pending_count = 0;

    pthread_mutex_lock(&g_session_mu);
    int err = 0;
    AgniSessionSlot* s = lookup_locked(handle, 0, &err);
    if (s == NULL)
    {
        pthread_mutex_unlock(&g_session_mu);
        // Destroying an already-destroyed valid-shaped handle is idempotent.
        return err == -ESTALE ? 0 : err;
    }
    if (s->state == AGNI_ANDROID_SESSION_CLOSING || s->state == AGNI_ANDROID_SESSION_CLOSED)
    {
        pthread_mutex_unlock(&g_session_mu);
        return 0;
    }
    s->state = AGNI_ANDROID_SESSION_CLOSING;
    g_last_state = AGNI_ANDROID_SESSION_CLOSING;
    pending_count = s->cleanup_count;
    for (uint32_t i = 0; i < pending_count; ++i)
    {
        pending[i] = s->cleanups[i];
        s->cleanups[i].fn = NULL;
        s->cleanups[i].ctx = NULL;
    }
    s->cleanup_count = 0;
    g_live_cleanups -= pending_count;
    pthread_mutex_unlock(&g_session_mu);

    // Run cleanups outside the session lock in reverse registration order (LIFO).
    for (uint32_t i = pending_count; i > 0; --i)
    {
        if (pending[i - 1u].fn != NULL)
        {
            pending[i - 1u].fn(pending[i - 1u].ctx);
        }
    }

    pthread_mutex_lock(&g_session_mu);
    s->state = AGNI_ANDROID_SESSION_CLOSED;
    s->in_use = 0;
    s->kind = 0;
    g_destroyed_total += 1u;
    g_live_sessions -= 1u;
    g_last_state = AGNI_ANDROID_SESSION_CLOSED;
    pthread_mutex_unlock(&g_session_mu);
    return 0;
}

void agni_android_session_get_stats(AgniAndroidSessionStats* out)
{
    if (out == NULL)
    {
        return;
    }
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&g_session_mu);
    out->created_total = g_created_total;
    out->destroyed_total = g_destroyed_total;
    out->live_sessions = g_live_sessions;
    out->live_cleanups = g_live_cleanups;
    out->last_state = g_last_state;
    pthread_mutex_unlock(&g_session_mu);
    out->live_reactors = agni_android_reactor_live_count();
    out->live_tls_slots = agni_android_tls_live_count();
}
