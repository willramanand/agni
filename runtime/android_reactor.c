// Agni Android Bionic runtime: monotonic clocks & API-28 epoll/eventfd/timerfd reactor (A2-04).

#include "android_runtime.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define AGNI_NS_PER_SEC UINT64_C(1000000000)
#define AGNI_NS_PER_MS UINT64_C(1000000)
#define AGNI_WAKE_TOKEN UINT64_C(0xFFFFFFFFFFFFFF01)
#define AGNI_TIMER_TOKEN UINT64_C(0xFFFFFFFFFFFFFF02)

struct AgniAndroidReactor
{
    int epoll_fd;
    int wake_fd;
    int timer_fd;
    int closed;
};

static uint32_t g_live_reactors = 0;

static int read_clock_ns(clockid_t clk, uint64_t* out_ns)
{
    if (out_ns == NULL)
    {
        return -EINVAL;
    }
    struct timespec ts;
    if (clock_gettime(clk, &ts) != 0)
    {
        return -errno;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= (long)AGNI_NS_PER_SEC)
    {
        return -EOVERFLOW;
    }
    const uint64_t sec = (uint64_t)ts.tv_sec;
    if (sec > UINT64_MAX / AGNI_NS_PER_SEC)
    {
        return -EOVERFLOW;
    }
    const uint64_t base = sec * AGNI_NS_PER_SEC;
    if ((uint64_t)ts.tv_nsec > UINT64_MAX - base)
    {
        return -EOVERFLOW;
    }
    *out_ns = base + (uint64_t)ts.tv_nsec;
    return 0;
}

int agni_android_clock_monotonic_ns(uint64_t* out_ns)
{
    return read_clock_ns(CLOCK_MONOTONIC, out_ns);
}

int agni_android_clock_realtime_ns(uint64_t* out_ns)
{
    return read_clock_ns(CLOCK_REALTIME, out_ns);
}

int agni_android_deadline_after_ns(uint64_t delta_ns, uint64_t* out_deadline_ns)
{
    if (out_deadline_ns == NULL)
    {
        return -EINVAL;
    }
    uint64_t now = 0;
    const int rc = agni_android_clock_monotonic_ns(&now);
    if (rc != 0)
    {
        return rc;
    }
    if (delta_ns > UINT64_MAX - now)
    {
        *out_deadline_ns = UINT64_MAX;
    }
    else
    {
        *out_deadline_ns = now + delta_ns;
    }
    return 0;
}

uint64_t agni_android_remaining_ns(uint64_t deadline_ns, uint64_t now_ns)
{
    if (deadline_ns == UINT64_MAX)
    {
        return UINT64_MAX;
    }
    return deadline_ns > now_ns ? (deadline_ns - now_ns) : 0u;
}

static void drain_u64_fd(int fd)
{
    uint64_t v = 0;
    for (;;)
    {
        const ssize_t n = read(fd, &v, sizeof(v));
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            break;
        }
    }
}

AgniAndroidReactor* agni_android_reactor_create(int* err_out)
{
    if (err_out != NULL)
    {
        *err_out = 0;
    }
    AgniAndroidReactor* r = (AgniAndroidReactor*)calloc(1, sizeof(*r));
    if (r == NULL)
    {
        if (err_out != NULL)
        {
            *err_out = -ENOMEM;
        }
        return NULL;
    }
    r->epoll_fd = -1;
    r->wake_fd = -1;
    r->timer_fd = -1;

    r->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (r->epoll_fd < 0)
    {
        goto fail;
    }
    r->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (r->wake_fd < 0)
    {
        goto fail;
    }
    r->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (r->timer_fd < 0)
    {
        goto fail;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = AGNI_WAKE_TOKEN;
    if (epoll_ctl(r->epoll_fd, EPOLL_CTL_ADD, r->wake_fd, &ev) != 0)
    {
        goto fail;
    }
    ev.data.u64 = AGNI_TIMER_TOKEN;
    if (epoll_ctl(r->epoll_fd, EPOLL_CTL_ADD, r->timer_fd, &ev) != 0)
    {
        goto fail;
    }

    __atomic_fetch_add(&g_live_reactors, 1u, __ATOMIC_SEQ_CST);
    return r;

fail:
    {
        const int err = -errno;
        if (r->timer_fd >= 0)
        {
            close(r->timer_fd);
        }
        if (r->wake_fd >= 0)
        {
            close(r->wake_fd);
        }
        if (r->epoll_fd >= 0)
        {
            close(r->epoll_fd);
        }
        free(r);
        if (err_out != NULL)
        {
            *err_out = err != 0 ? err : -EIO;
        }
        return NULL;
    }
}

int agni_android_reactor_fd(const AgniAndroidReactor* r)
{
    if (r == NULL || r->closed)
    {
        return -EBADF;
    }
    return r->epoll_fd;
}

int agni_android_reactor_add(AgniAndroidReactor* r, int fd, uint32_t events, uint64_t token)
{
    if (r == NULL || r->closed || fd < 0)
    {
        return -EINVAL;
    }
    if (token == AGNI_WAKE_TOKEN || token == AGNI_TIMER_TOKEN)
    {
        return -EINVAL;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.u64 = token;
    if (epoll_ctl(r->epoll_fd, EPOLL_CTL_ADD, fd, &ev) != 0)
    {
        return -errno;
    }
    return 0;
}

int agni_android_reactor_mod(AgniAndroidReactor* r, int fd, uint32_t events, uint64_t token)
{
    if (r == NULL || r->closed || fd < 0)
    {
        return -EINVAL;
    }
    if (token == AGNI_WAKE_TOKEN || token == AGNI_TIMER_TOKEN)
    {
        return -EINVAL;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.u64 = token;
    if (epoll_ctl(r->epoll_fd, EPOLL_CTL_MOD, fd, &ev) != 0)
    {
        return -errno;
    }
    return 0;
}

int agni_android_reactor_del(AgniAndroidReactor* r, int fd)
{
    if (r == NULL || r->closed || fd < 0)
    {
        return -EINVAL;
    }
    if (epoll_ctl(r->epoll_fd, EPOLL_CTL_DEL, fd, NULL) != 0)
    {
        return -errno;
    }
    return 0;
}

int agni_android_reactor_wake(AgniAndroidReactor* r)
{
    if (r == NULL || r->closed)
    {
        return -EBADF;
    }
    const uint64_t one = 1u;
    for (;;)
    {
        const ssize_t n = write(r->wake_fd, &one, sizeof(one));
        if (n == (ssize_t)sizeof(one))
        {
            return 0;
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n < 0 && errno == EAGAIN)
        {
            return 0; // Counter already saturated / woken.
        }
        return -errno;
    }
}

int agni_android_reactor_arm_timer_ns(AgniAndroidReactor* r, uint64_t delta_ns)
{
    if (r == NULL || r->closed)
    {
        return -EBADF;
    }
    struct itimerspec spec;
    memset(&spec, 0, sizeof(spec));
    if (delta_ns > 0)
    {
        spec.it_value.tv_sec = (time_t)(delta_ns / AGNI_NS_PER_SEC);
        spec.it_value.tv_nsec = (long)(delta_ns % AGNI_NS_PER_SEC);
        if (spec.it_value.tv_sec == 0 && spec.it_value.tv_nsec == 0)
        {
            spec.it_value.tv_nsec = 1;
        }
    }
    if (timerfd_settime(r->timer_fd, 0, &spec, NULL) != 0)
    {
        return -errno;
    }
    return 0;
}

int agni_android_reactor_wait(AgniAndroidReactor* r, uint64_t deadline_ns, uint64_t* out_tokens, uint32_t* out_events,
                              int max_events, int* out_woken, int* out_timer_fired)
{
    if (out_woken != NULL)
    {
        *out_woken = 0;
    }
    if (out_timer_fired != NULL)
    {
        *out_timer_fired = 0;
    }
    if (r == NULL || r->closed || max_events <= 0 || max_events > 256)
    {
        return -EINVAL;
    }
    if (out_tokens == NULL || out_events == NULL)
    {
        return -EINVAL;
    }
    struct epoll_event evs[256];
    for (;;)
    {
        int timeout_ms = -1;
        if (deadline_ns != UINT64_MAX)
        {
            uint64_t now = 0;
            const int clk_rc = agni_android_clock_monotonic_ns(&now);
            if (clk_rc != 0)
            {
                return clk_rc;
            }
            const uint64_t rem = agni_android_remaining_ns(deadline_ns, now);
            if (rem == 0)
            {
                timeout_ms = 0;
            }
            else
            {
                const uint64_t ms = (rem + AGNI_NS_PER_MS - 1u) / AGNI_NS_PER_MS;
                timeout_ms = ms > (uint64_t)INT_MAX ? INT_MAX : (int)ms;
            }
        }
        const int n = epoll_wait(r->epoll_fd, evs, max_events, timeout_ms);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -errno;
        }
        int emitted = 0;
        for (int i = 0; i < n; ++i)
        {
            const uint64_t tok = evs[i].data.u64;
            if (tok == AGNI_WAKE_TOKEN)
            {
                drain_u64_fd(r->wake_fd);
                if (out_woken != NULL)
                {
                    *out_woken = 1;
                }
            }
            else if (tok == AGNI_TIMER_TOKEN)
            {
                drain_u64_fd(r->timer_fd);
                if (out_timer_fired != NULL)
                {
                    *out_timer_fired = 1;
                }
            }
            else
            {
                out_tokens[emitted] = tok;
                out_events[emitted] = evs[i].events;
                emitted += 1;
            }
        }
        return emitted;
    }
}

int agni_android_reactor_close(AgniAndroidReactor* r)
{
    if (r == NULL)
    {
        return -EINVAL;
    }
    if (r->closed)
    {
        return 0;
    }
    r->closed = 1;
    if (r->timer_fd >= 0)
    {
        close(r->timer_fd);
        r->timer_fd = -1;
    }
    if (r->wake_fd >= 0)
    {
        close(r->wake_fd);
        r->wake_fd = -1;
    }
    if (r->epoll_fd >= 0)
    {
        close(r->epoll_fd);
        r->epoll_fd = -1;
    }
    __atomic_fetch_sub(&g_live_reactors, 1u, __ATOMIC_SEQ_CST);
    free(r);
    return 0;
}

uint32_t agni_android_reactor_live_count(void)
{
    return __atomic_load_n(&g_live_reactors, __ATOMIC_SEQ_CST);
}
