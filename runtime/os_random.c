// VG5 (pay for what you use): the OS CSPRNG behind std::random::os::fill and the default
// std::collection::Map key. Its own member of builtins.a, so the linker pulls it (and, on
// Windows, the bcrypt import library its directive names) only when a program references
// agni_rt_os_random: a program with no hash map default key and no std::random::os links
// neither. Declarations are spelled out: the member builds without C library headers.
//
// Returns 0 once `len` bytes at `out` hold OS random bytes, -1 when the OS source failed or
// the target has none (the Crux caller panics; never hands back unfilled bytes as random).

#include <stddef.h>

#if defined(_WIN32)
#pragma comment(lib, "bcrypt")
__declspec(dllimport) long __stdcall BCryptGenRandom(void* algorithm, unsigned char* buffer, unsigned long count,
                                                     unsigned long flags);
#define AGNI_BCRYPT_USE_SYSTEM_PREFERRED_RNG 0x00000002UL
#elif defined(__ANDROID__)
#include <errno.h>
#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>
#elif defined(__linux__)
long getrandom(void* buffer, size_t length, unsigned int flags);
int* __errno_location(void);
#define AGNI_EINTR 4
#elif defined(__APPLE__)
void arc4random_buf(void* buffer, size_t length);
#endif

int agni_rt_os_random(unsigned char* out, size_t len)
{
#if defined(_WIN32)
    size_t offset = 0;
    while (offset < len)
    {
        size_t chunk = len - offset;
        if (chunk > 0x7FFFFFFFU)
        {
            chunk = 0x7FFFFFFFU;
        }
        if (BCryptGenRandom(NULL, out + offset, (unsigned long)chunk, AGNI_BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        {
            return -1;
        }
        offset += chunk;
    }
    return 0;
#elif defined(__ANDROID__)
    if (len == 0)
    {
        return 0;
    }
    if (out == NULL)
    {
        return -1;
    }
    size_t offset = 0;
    int use_urandom = 0;
    while (offset < len && !use_urandom)
    {
        const ssize_t got = getrandom(out + offset, len - offset, 0);
        if (got > 0)
        {
            offset += (size_t)got;
            continue;
        }
        if (got == 0)
        {
            return -1;
        }
        const int err = errno;
        if (err == EINTR)
        {
            continue;
        }
        if (err == ENOSYS)
        {
            use_urandom = 1;
            break;
        }
        return -1;
    }
    if (use_urandom)
    {
        int fd = -1;
        do
        {
            fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        } while (fd < 0 && errno == EINTR);
        if (fd < 0)
        {
            return -1;
        }
        while (offset < len)
        {
            const ssize_t got = read(fd, out + offset, len - offset);
            if (got > 0)
            {
                offset += (size_t)got;
                continue;
            }
            if (got == 0)
            {
                close(fd);
                return -1;
            }
            if (errno == EINTR)
            {
                continue;
            }
            close(fd);
            return -1;
        }
        close(fd);
    }
    return 0;
#elif defined(__linux__)
    size_t offset = 0;
    while (offset < len)
    {
        const long got = getrandom(out + offset, len - offset, 0);
        if (got > 0)
        {
            offset += (size_t)got;
            continue;
        }
        if (got < 0 && *__errno_location() == AGNI_EINTR)
        {
            continue;
        }
        return -1;
    }
    return 0;
#elif defined(__APPLE__)
    if (len > 0)
    {
        arc4random_buf(out, len);
    }
    return 0;
#else
    (void)out;
    return len == 0 ? 0 : -1;
#endif
}
