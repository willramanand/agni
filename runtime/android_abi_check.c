// Agni Android Bionic C ABI layout & calling-convention twins fixture (A2-02).
// Compiles under NDK Clang for android-arm64 (arm64-v8a) and android-x64 (x86_64) at API 28+.
// Emits machine-readable JSON or validates all compile-time layout assertions matching
// stdlib/std/sys/posix.agni and stdlib/std/sys/android.agni.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

// LP64 checks common to both arm64-v8a and x86_64 Android.
_Static_assert(sizeof(void*) == 8, "Android arm64/x64 must be LP64");
_Static_assert(sizeof(long) == 8, "LP64 long must be 8 bytes");
_Static_assert(sizeof(size_t) == 8, "LP64 size_t must be 8 bytes");
_Static_assert(sizeof(off_t) == 8, "Android Bionic off_t must be 64-bit");
_Static_assert(sizeof(struct timespec) == 16, "timespec must be 16 bytes");
_Static_assert(offsetof(struct timespec, tv_sec) == 0, "timespec.tv_sec offset");
_Static_assert(offsetof(struct timespec, tv_nsec) == 8, "timespec.tv_nsec offset");
_Static_assert(sizeof(struct sockaddr_in) == 16, "sockaddr_in size");
_Static_assert(sizeof(struct sockaddr_in6) == 28, "sockaddr_in6 size");
_Static_assert(sizeof(struct sockaddr_un) == 110, "sockaddr_un size");

// Architecture-specific ABI assertions verified against Bionic headers.
#if defined(__aarch64__)
_Static_assert((char)-1 > 0, "AAPCS64 plain char must be unsigned");
_Static_assert(sizeof(struct epoll_event) == 16, "arm64 epoll_event is 16 bytes");
_Static_assert(offsetof(struct epoll_event, data) == 8, "arm64 epoll_event.data offset 8");
_Static_assert(O_DIRECTORY == 040000, "arm64 O_DIRECTORY");
_Static_assert(O_NOFOLLOW == 0100000, "arm64 O_NOFOLLOW");
#elif defined(__x86_64__)
_Static_assert((char)-1 < 0, "SysV x86_64 plain char must be signed");
_Static_assert(sizeof(struct epoll_event) == 12, "x86_64 epoll_event is 12 bytes (packed)");
_Static_assert(offsetof(struct epoll_event, data) == 4, "x86_64 epoll_event.data offset 4");
_Static_assert(O_DIRECTORY == 0200000, "x86_64 O_DIRECTORY");
_Static_assert(O_NOFOLLOW == 0400000, "x86_64 O_NOFOLLOW");
#endif

// Bionic sysconf & errno constants (must NOT confuse with glibc values!).
#if defined(__ANDROID__)
_Static_assert(_SC_PAGESIZE == 39, "Bionic _SC_PAGESIZE must be 39 (0x27), not glibc 30");
_Static_assert(_SC_NPROCESSORS_ONLN == 97, "Bionic _SC_NPROCESSORS_ONLN must be 97, not glibc 84");
_Static_assert(AT_FDCWD == -100, "AT_FDCWD");
_Static_assert(AT_REMOVEDIR == 0x200, "AT_REMOVEDIR");
_Static_assert(AT_SYMLINK_NOFOLLOW == 0x100, "AT_SYMLINK_NOFOLLOW");
_Static_assert(EINTR == 4, "EINTR");
_Static_assert(ENOENT == 2, "ENOENT");
_Static_assert(EAGAIN == 11, "EAGAIN");
_Static_assert(ENOSYS == 38, "ENOSYS");
#endif

// Calling-convention twin functions: narrow scalars, HFA, indirect return, varargs.
typedef struct AgniAbiHfa4f {
    float x, y, z, w;
} AgniAbiHfa4f;

typedef struct AgniAbiLargeRet {
    uint64_t a, b, c, d;
} AgniAbiLargeRet;

int8_t agni_abi_twin_narrow(int8_t a, uint8_t b, int16_t c, uint16_t d) {
    return (int8_t)((int)a + (int)b + (int)c + (int)d);
}

AgniAbiHfa4f agni_abi_twin_hfa(AgniAbiHfa4f v, float scale) {
    AgniAbiHfa4f r = {v.x * scale, v.y * scale, v.z * scale, v.w * scale};
    return r;
}

AgniAbiLargeRet agni_abi_twin_large_ret(uint64_t seed) {
    AgniAbiLargeRet r = {seed + 1u, seed + 2u, seed + 3u, seed + 4u};
    return r;
}

int64_t agni_abi_twin_varargs(int count, ...) {
    va_list ap;
    va_start(ap, count);
    int64_t sum = 0;
    for (int i = 0; i < count; ++i) {
        sum += va_arg(ap, int64_t);
    }
    va_end(ap);
    return sum;
}

void agni_abi_dump_json(FILE* out) {
    fprintf(out,
            "{\n"
            "  \"sizeof_stat\": %zu,\n"
            "  \"offsetof_stat_st_mode\": %zu,\n"
            "  \"offsetof_stat_st_size\": %zu,\n"
            "  \"offsetof_stat_st_mtim\": %zu,\n"
            "  \"sizeof_dirent\": %zu,\n"
            "  \"offsetof_dirent_d_ino\": %zu,\n"
            "  \"offsetof_dirent_d_type\": %zu,\n"
            "  \"offsetof_dirent_d_name\": %zu,\n"
            "  \"sizeof_timespec\": %zu,\n"
            "  \"sizeof_sockaddr_in\": %zu,\n"
            "  \"sizeof_sockaddr_in6\": %zu,\n"
            "  \"sizeof_sockaddr_un\": %zu,\n"
            "  \"sizeof_epoll_event\": %zu,\n"
            "  \"offsetof_epoll_event_data\": %zu,\n"
            "  \"sizeof_pthread_mutex_t\": %zu,\n"
            "  \"sizeof_pthread_cond_t\": %zu,\n"
            "  \"sizeof_sigaction\": %zu,\n"
            "  \"sizeof_termios\": %zu,\n"
            "  \"sizeof_msghdr\": %zu,\n"
            "  \"sizeof_rlimit\": %zu,\n"
            "  \"sc_pagesize\": %d,\n"
            "  \"sc_nprocessors_onln\": %d,\n"
            "  \"plain_char_signed\": %s,\n"
            "  \"o_directory\": %d,\n"
            "  \"o_nofollow\": %d\n"
            "}\n",
            sizeof(struct stat),
            offsetof(struct stat, st_mode),
            offsetof(struct stat, st_size),
            offsetof(struct stat, st_mtim),
            sizeof(struct dirent),
            offsetof(struct dirent, d_ino),
            offsetof(struct dirent, d_type),
            offsetof(struct dirent, d_name),
            sizeof(struct timespec),
            sizeof(struct sockaddr_in),
            sizeof(struct sockaddr_in6),
            sizeof(struct sockaddr_un),
            sizeof(struct epoll_event),
            offsetof(struct epoll_event, data),
            sizeof(pthread_mutex_t),
            sizeof(pthread_cond_t),
            sizeof(struct sigaction),
            sizeof(struct termios),
            sizeof(struct msghdr),
            sizeof(struct rlimit),
            _SC_PAGESIZE,
            _SC_NPROCESSORS_ONLN,
            ((char)-1 < 0) ? "true" : "false",
            O_DIRECTORY,
            O_NOFOLLOW);
}
