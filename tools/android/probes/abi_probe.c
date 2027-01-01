/*
 * Android Bionic ABI & ARM64/x64 Calling-Convention Probe (ISO-01..03 / QA-01 / A1-03 / A2-02)
 * Compiles with NDK r30 for aarch64-linux-android28 and x86_64-linux-android28.
 * Reports exact sizeof/alignof/offsetof for stat, dirent, timespec, sockaddr, pthread, epoll,
 * plus char signedness, LP64 widths, ARM64 x18/varargs/HFA calling-convention twin symbols.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#if !defined(__ANDROID__)
#error "abi_probe.c must be compiled for Android Bionic"
#endif

#if defined(__aarch64__)
#define PROBE_ARCH "arm64-v8a"
#define PROBE_TRIPLE "aarch64-linux-android"
#elif defined(__x86_64__)
#define PROBE_ARCH "x86_64"
#define PROBE_TRIPLE "x86_64-linux-android"
#else
#error "Unsupported Android ABI"
#endif

/* Compile-time LP64 invariants */
_Static_assert(sizeof(void*) == 8, "Expected LP64 pointer size");
_Static_assert(sizeof(long) == 8, "Expected LP64 long size");
_Static_assert(sizeof(int) == 4, "Expected 32-bit int");
#if defined(__aarch64__)
_Static_assert(((char)-1) < 0 ? 0 : 1, "Android ARM64 plain char must be unsigned");
#elif defined(__x86_64__)
_Static_assert(((char)-1) < 0 ? 1 : 0, "Android x86_64 plain char must be signed");
#endif

/* ABI Twin functions inspected via disassembly & runtime tests */
typedef struct Hfa4f {
    float a, b, c, d;
} Hfa4f;

typedef struct Hfa2d {
    double x, y;
} Hfa2d;

__attribute__((visibility("default"), noinline))
int agni_probe_char_sign(char c) {
    return (int)c;
}

__attribute__((visibility("default"), noinline))
Hfa4f agni_probe_hfa4f_add(Hfa4f lhs, Hfa4f rhs) {
    Hfa4f out;
    out.a = lhs.a + rhs.a;
    out.b = lhs.b + rhs.b;
    out.c = lhs.c + rhs.c;
    out.d = lhs.d + rhs.d;
    return out;
}

__attribute__((visibility("default"), noinline))
Hfa2d agni_probe_hfa2d_scale(Hfa2d v, double s) {
    Hfa2d out;
    out.x = v.x * s;
    out.y = v.y * s;
    return out;
}

__attribute__((visibility("default"), noinline))
int64_t agni_probe_varargs_sum(int count, ...) {
    va_list ap;
    va_start(ap, count);
    int64_t sum = 0;
    for (int i = 0; i < count; ++i) {
        sum += va_arg(ap, int64_t);
    }
    va_end(ap);
    return sum;
}

__attribute__((visibility("default"), noinline))
uint64_t agni_probe_stack_pressure_leaf(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                        uint64_t e, uint64_t f, uint64_t g, uint64_t h,
                                        uint64_t i, uint64_t j) {
    /* Designed to verify ARM64 never allocates x18 under register pressure */
    volatile uint64_t t0 = a ^ e;
    volatile uint64_t t1 = b + f;
    volatile uint64_t t2 = c ^ g;
    volatile uint64_t t3 = d + h;
    volatile uint64_t t4 = (t0 * 31u) ^ (t1 + i);
    volatile uint64_t t5 = (t2 * 17u) ^ (t3 + j);
    volatile uint64_t t6 = t4 + t5 + (a * b) + (c * d) + (e * f) + (g * h) + (i * j);
    return t6;
}

static void print_field(const char* name, size_t off, size_t sz, int* first) {
    if (!*first) {
        putchar(',');
    }
    *first = 0;
    printf("\n        \"%s\": {\"offset\": %zu, \"size\": %zu}", name, off, sz);
}

static void print_const(const char* name, long long val, int* first) {
    if (!*first) {
        putchar(',');
    }
    *first = 0;
    printf("\n    \"%s\": %lld", name, val);
}

#define FIELD(st, f) print_field(#f, offsetof(st, f), sizeof(((st*)0)->f), &ff)

int main(void) {
    int first = 1;
    int ff = 1;
    long page_size = sysconf(_SC_PAGESIZE);

    printf("{\n");
    printf("  \"schema\": 1,\n");
    printf("  \"abi\": \"%s\",\n", PROBE_ARCH);
    printf("  \"triple\": \"%s\",\n", PROBE_TRIPLE);
    printf("  \"api_level\": %d,\n", __ANDROID_API__);
    printf("  \"pointer_size\": %zu,\n", sizeof(void*));
    printf("  \"long_size\": %zu,\n", sizeof(long));
    printf("  \"char_is_signed\": %s,\n", ((char)-1) < 0 ? "true" : "false");
    printf("  \"runtime_page_size\": %ld,\n", page_size);
    printf("  \"structs\": {\n");

    /* stat */
    printf("    \"stat\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct stat), alignof(struct stat));
    ff = 1;
    FIELD(struct stat, st_dev);
    FIELD(struct stat, st_ino);
    FIELD(struct stat, st_mode);
    FIELD(struct stat, st_nlink);
    FIELD(struct stat, st_uid);
    FIELD(struct stat, st_gid);
    FIELD(struct stat, st_rdev);
    FIELD(struct stat, st_size);
    FIELD(struct stat, st_blksize);
    FIELD(struct stat, st_blocks);
    FIELD(struct stat, st_atim);
    FIELD(struct stat, st_mtim);
    FIELD(struct stat, st_ctim);
    printf("\n    }},\n");

    /* dirent */
    printf("    \"dirent\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct dirent), alignof(struct dirent));
    ff = 1;
    FIELD(struct dirent, d_ino);
    FIELD(struct dirent, d_off);
    FIELD(struct dirent, d_reclen);
    FIELD(struct dirent, d_type);
    FIELD(struct dirent, d_name);
    printf("\n    }},\n");

    /* timespec */
    printf("    \"timespec\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct timespec), alignof(struct timespec));
    ff = 1;
    FIELD(struct timespec, tv_sec);
    FIELD(struct timespec, tv_nsec);
    printf("\n    }},\n");

    /* sockaddr_in */
    printf("    \"sockaddr_in\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct sockaddr_in), alignof(struct sockaddr_in));
    ff = 1;
    FIELD(struct sockaddr_in, sin_family);
    FIELD(struct sockaddr_in, sin_port);
    FIELD(struct sockaddr_in, sin_addr);
    printf("\n    }},\n");

    /* sockaddr_in6 */
    printf("    \"sockaddr_in6\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct sockaddr_in6), alignof(struct sockaddr_in6));
    ff = 1;
    FIELD(struct sockaddr_in6, sin6_family);
    FIELD(struct sockaddr_in6, sin6_port);
    FIELD(struct sockaddr_in6, sin6_flowinfo);
    FIELD(struct sockaddr_in6, sin6_addr);
    FIELD(struct sockaddr_in6, sin6_scope_id);
    printf("\n    }},\n");

    /* sockaddr_un */
    printf("    \"sockaddr_un\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct sockaddr_un), alignof(struct sockaddr_un));
    ff = 1;
    FIELD(struct sockaddr_un, sun_family);
    FIELD(struct sockaddr_un, sun_path);
    printf("\n    }},\n");

    /* pthread types */
    printf("    \"pthread_mutex_t\": {\"size\": %zu, \"align\": %zu, \"fields\": {}},\n",
           sizeof(pthread_mutex_t), alignof(pthread_mutex_t));
    printf("    \"pthread_cond_t\": {\"size\": %zu, \"align\": %zu, \"fields\": {}},\n",
           sizeof(pthread_cond_t), alignof(pthread_cond_t));
    printf("    \"pthread_attr_t\": {\"size\": %zu, \"align\": %zu, \"fields\": {}},\n",
           sizeof(pthread_attr_t), alignof(pthread_attr_t));

    /* epoll_event */
    printf("    \"epoll_event\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct epoll_event), alignof(struct epoll_event));
    ff = 1;
    FIELD(struct epoll_event, events);
    FIELD(struct epoll_event, data);
    printf("\n    }},\n");

    /* pollfd */
    printf("    \"pollfd\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct pollfd), alignof(struct pollfd));
    ff = 1;
    FIELD(struct pollfd, fd);
    FIELD(struct pollfd, events);
    FIELD(struct pollfd, revents);
    printf("\n    }},\n");

    /* iovec */
    printf("    \"iovec\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct iovec), alignof(struct iovec));
    ff = 1;
    FIELD(struct iovec, iov_base);
    FIELD(struct iovec, iov_len);
    printf("\n    }},\n");

    /* rlimit */
    printf("    \"rlimit\": {\"size\": %zu, \"align\": %zu, \"fields\": {",
           sizeof(struct rlimit), alignof(struct rlimit));
    ff = 1;
    FIELD(struct rlimit, rlim_cur);
    FIELD(struct rlimit, rlim_max);
    printf("\n    }}\n");
    printf("  },\n");

    printf("  \"constants\": {");
    first = 1;
    print_const("O_RDONLY", O_RDONLY, &first);
    print_const("O_WRONLY", O_WRONLY, &first);
    print_const("O_RDWR", O_RDWR, &first);
    print_const("O_CREAT", O_CREAT, &first);
    print_const("O_TRUNC", O_TRUNC, &first);
    print_const("O_CLOEXEC", O_CLOEXEC, &first);
    print_const("O_DIRECTORY", O_DIRECTORY, &first);
    print_const("O_NOFOLLOW", O_NOFOLLOW, &first);
    print_const("O_NONBLOCK", O_NONBLOCK, &first);
    print_const("EINTR", EINTR, &first);
    print_const("EAGAIN", EAGAIN, &first);
    print_const("ENOENT", ENOENT, &first);
    print_const("EINVAL", EINVAL, &first);
    print_const("ENOSYS", ENOSYS, &first);
    print_const("EPOLL_CLOEXEC", EPOLL_CLOEXEC, &first);
    print_const("EPOLL_CTL_ADD", EPOLL_CTL_ADD, &first);
    print_const("EPOLLIN", EPOLLIN, &first);
    print_const("EPOLLOUT", EPOLLOUT, &first);
    print_const("CLOCK_MONOTONIC", CLOCK_MONOTONIC, &first);
    print_const("CLOCK_REALTIME", CLOCK_REALTIME, &first);
    print_const("AF_INET", AF_INET, &first);
    print_const("AF_INET6", AF_INET6, &first);
    print_const("AF_UNIX", AF_UNIX, &first);
    print_const("SOCK_STREAM", SOCK_STREAM, &first);
    print_const("SOCK_DGRAM", SOCK_DGRAM, &first);
    print_const("_SC_PAGESIZE", _SC_PAGESIZE, &first);
    printf("\n  },\n");

    /* Verify twin behaviors at runtime */
    Hfa4f a4 = {1.0f, 2.0f, 3.0f, 4.0f};
    Hfa4f b4 = {10.0f, 20.0f, 30.0f, 40.0f};
    Hfa4f r4 = agni_probe_hfa4f_add(a4, b4);
    Hfa2d r2 = agni_probe_hfa2d_scale((Hfa2d){1.5, 2.5}, 4.0);
    int64_t vsum = agni_probe_varargs_sum(5, (int64_t)10, (int64_t)20, (int64_t)30, (int64_t)40, (int64_t)50);
    int csign = agni_probe_char_sign((char)-1);
    uint64_t leaf = agni_probe_stack_pressure_leaf(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
    int ok = (r4.a == 11.0f && r4.d == 44.0f && r2.x == 6.0 && r2.y == 10.0 && vsum == 150 && leaf != 0);

    printf("  \"twin_checks\": {\n");
    printf("    \"char_minus_one\": %d,\n", csign);
    printf("    \"hfa4f_sum_d\": %.1f,\n", (double)r4.d);
    printf("    \"hfa2d_scaled_y\": %.1f,\n", r2.y);
    printf("    \"varargs_sum\": %lld,\n", (long long)vsum);
    printf("    \"stack_pressure_hash\": %llu,\n", (unsigned long long)leaf);
    printf("    \"passed\": %s\n", ok ? "true" : "false");
    printf("  }\n}\n");
    return ok ? 0 : 1;
}
