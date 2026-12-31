#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/openat2.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#if defined(__aarch64__)
#define PROBE_ARCH "aarch64"
#elif defined(__x86_64__)
#define PROBE_ARCH "x86_64"
#else
#error "unsupported architecture for linux_abi_probe.c"
#endif

static void print_const(const char* name, long long val, int* first) {
    if (!*first) {
        putchar(',');
    }
    *first = 0;
    printf("\n    \"%s\": %lld", name, val);
}

static void print_uconst(const char* name, unsigned long long val, int* first) {
    if (!*first) {
        putchar(',');
    }
    *first = 0;
    printf("\n    \"%s\": %llu", name, val);
}

static void print_bool(const char* name, int val, int* first) {
    if (!*first) {
        putchar(',');
    }
    *first = 0;
    printf("\n    \"%s\": %s", name, val ? "true" : "false");
}

static void print_struct_field(const char* name, size_t off, size_t sz, int* first) {
    if (!*first) {
        putchar(',');
    }
    *first = 0;
    printf("\n        \"%s\": {\"offset\": %zu, \"size\": %zu}", name, off, sz);
}

#define FIELD(st, f) print_struct_field(#f, offsetof(st, f), sizeof(((st*)0)->f), &ff)

int main(void) {
    int first = 1;
    printf("{\n");
    printf("  \"arch\": \"%s\",\n", PROBE_ARCH);
    printf("  \"pointer_size\": %zu,\n", sizeof(void*));

    printf("  \"structs\": {");
    int sf = 1;

    /* epoll_event */
    if (!sf) putchar(',');
    sf = 0;
    printf("\n    \"epoll_event\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct epoll_event), alignof(struct epoll_event));
    int ff = 1;
    FIELD(struct epoll_event, events);
    FIELD(struct epoll_event, data);
    printf("\n      }\n    }");

    /* stat */
    printf(",\n    \"stat\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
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
    printf("\n      }\n    }");

    /* dirent */
    printf(",\n    \"dirent\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct dirent), alignof(struct dirent));
    ff = 1;
    FIELD(struct dirent, d_ino);
    FIELD(struct dirent, d_off);
    FIELD(struct dirent, d_reclen);
    FIELD(struct dirent, d_type);
    FIELD(struct dirent, d_name);
    printf("\n      }\n    }");

    /* timespec */
    printf(",\n    \"timespec\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct timespec), alignof(struct timespec));
    ff = 1;
    FIELD(struct timespec, tv_sec);
    FIELD(struct timespec, tv_nsec);
    printf("\n      }\n    }");

    /* itimerspec */
    printf(",\n    \"itimerspec\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct itimerspec), alignof(struct itimerspec));
    ff = 1;
    FIELD(struct itimerspec, it_interval);
    FIELD(struct itimerspec, it_value);
    printf("\n      }\n    }");

    /* timeval */
    printf(",\n    \"timeval\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct timeval), alignof(struct timeval));
    ff = 1;
    FIELD(struct timeval, tv_sec);
    FIELD(struct timeval, tv_usec);
    printf("\n      }\n    }");

    /* pollfd */
    printf(",\n    \"pollfd\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct pollfd), alignof(struct pollfd));
    ff = 1;
    FIELD(struct pollfd, fd);
    FIELD(struct pollfd, events);
    FIELD(struct pollfd, revents);
    printf("\n      }\n    }");

    /* pthread_attr_t */
    printf(",\n    \"pthread_attr_t\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {}\n    }",
           sizeof(pthread_attr_t), alignof(pthread_attr_t));

    /* sockaddr_un */
    printf(",\n    \"sockaddr_un\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct sockaddr_un), alignof(struct sockaddr_un));
    ff = 1;
    FIELD(struct sockaddr_un, sun_family);
    FIELD(struct sockaddr_un, sun_path);
    printf("\n      }\n    }");

    /* sockaddr_in */
    printf(",\n    \"sockaddr_in\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct sockaddr_in), alignof(struct sockaddr_in));
    ff = 1;
    FIELD(struct sockaddr_in, sin_family);
    FIELD(struct sockaddr_in, sin_port);
    FIELD(struct sockaddr_in, sin_addr);
    printf("\n      }\n    }");

    /* sockaddr_in6 */
    printf(",\n    \"sockaddr_in6\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct sockaddr_in6), alignof(struct sockaddr_in6));
    ff = 1;
    FIELD(struct sockaddr_in6, sin6_family);
    FIELD(struct sockaddr_in6, sin6_port);
    FIELD(struct sockaddr_in6, sin6_flowinfo);
    FIELD(struct sockaddr_in6, sin6_addr);
    FIELD(struct sockaddr_in6, sin6_scope_id);
    printf("\n      }\n    }");

    /* ip_mreq */
    printf(",\n    \"ip_mreq\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct ip_mreq), alignof(struct ip_mreq));
    ff = 1;
    FIELD(struct ip_mreq, imr_multiaddr);
    FIELD(struct ip_mreq, imr_interface);
    printf("\n      }\n    }");

    /* ipv6_mreq */
    printf(",\n    \"ipv6_mreq\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct ipv6_mreq), alignof(struct ipv6_mreq));
    ff = 1;
    FIELD(struct ipv6_mreq, ipv6mr_multiaddr);
    FIELD(struct ipv6_mreq, ipv6mr_interface);
    printf("\n      }\n    }");

    /* iovec */
    printf(",\n    \"iovec\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct iovec), alignof(struct iovec));
    ff = 1;
    FIELD(struct iovec, iov_base);
    FIELD(struct iovec, iov_len);
    printf("\n      }\n    }");

    /* msghdr */
    printf(",\n    \"msghdr\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct msghdr), alignof(struct msghdr));
    ff = 1;
    FIELD(struct msghdr, msg_name);
    FIELD(struct msghdr, msg_namelen);
    FIELD(struct msghdr, msg_iov);
    FIELD(struct msghdr, msg_iovlen);
    FIELD(struct msghdr, msg_control);
    FIELD(struct msghdr, msg_controllen);
    FIELD(struct msghdr, msg_flags);
    printf("\n      }\n    }");

    /* mmsghdr */
    printf(",\n    \"mmsghdr\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct mmsghdr), alignof(struct mmsghdr));
    ff = 1;
    FIELD(struct mmsghdr, msg_hdr);
    FIELD(struct mmsghdr, msg_len);
    printf("\n      }\n    }");

    /* rlimit */
    printf(",\n    \"rlimit\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct rlimit), alignof(struct rlimit));
    ff = 1;
    FIELD(struct rlimit, rlim_cur);
    FIELD(struct rlimit, rlim_max);
    printf("\n      }\n    }");

    /* inotify_event */
    printf(",\n    \"inotify_event\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct inotify_event), alignof(struct inotify_event));
    ff = 1;
    FIELD(struct inotify_event, wd);
    FIELD(struct inotify_event, mask);
    FIELD(struct inotify_event, cookie);
    FIELD(struct inotify_event, len);
    print_struct_field("name", offsetof(struct inotify_event, name), 0, &ff);
    printf("\n      }\n    }");

    /* open_how */
    printf(",\n    \"open_how\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct open_how), alignof(struct open_how));
    ff = 1;
    FIELD(struct open_how, flags);
    FIELD(struct open_how, mode);
    FIELD(struct open_how, resolve);
    printf("\n      }\n    }");

    /* sigaction */
    printf(",\n    \"sigaction\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct sigaction), alignof(struct sigaction));
    ff = 1;
    FIELD(struct sigaction, sa_handler);
    FIELD(struct sigaction, sa_mask);
    FIELD(struct sigaction, sa_flags);
    printf("\n      }\n    }");

    /* termios */
    printf(",\n    \"termios\": {\n      \"size\": %zu,\n      \"align\": %zu,\n      \"fields\": {",
           sizeof(struct termios), alignof(struct termios));
    ff = 1;
    FIELD(struct termios, c_iflag);
    FIELD(struct termios, c_oflag);
    FIELD(struct termios, c_cflag);
    FIELD(struct termios, c_lflag);
    FIELD(struct termios, c_cc);
    printf("\n      }\n    }");

    printf("\n  },\n");

    /* constants */
    printf("  \"constants\": {");
    first = 1;
    /* Open flags */
    print_const("O_RDONLY", O_RDONLY, &first);
    print_const("O_WRONLY", O_WRONLY, &first);
    print_const("O_RDWR", O_RDWR, &first);
    print_const("O_CREAT", O_CREAT, &first);
    print_const("O_EXCL", O_EXCL, &first);
    print_const("O_TRUNC", O_TRUNC, &first);
    print_const("O_APPEND", O_APPEND, &first);
    print_const("O_NONBLOCK", O_NONBLOCK, &first);
    print_const("O_CLOEXEC", O_CLOEXEC, &first);
    print_const("O_DIRECTORY", O_DIRECTORY, &first);
    print_const("O_NOFOLLOW", O_NOFOLLOW, &first);
    print_const("O_PATH", O_PATH, &first);
#ifdef O_LARGEFILE
    print_const("O_LARGEFILE", O_LARGEFILE, &first);
#endif
#ifdef O_DIRECT
    print_const("O_DIRECT", O_DIRECT, &first);
#endif

    /* *at flags */
    print_const("AT_FDCWD", AT_FDCWD, &first);
    print_const("AT_REMOVEDIR", AT_REMOVEDIR, &first);
    print_const("AT_SYMLINK_NOFOLLOW", AT_SYMLINK_NOFOLLOW, &first);

    /* openat2 */
    print_uconst("RESOLVE_NO_XDEV", RESOLVE_NO_XDEV, &first);
    print_uconst("RESOLVE_NO_MAGICLINKS", RESOLVE_NO_MAGICLINKS, &first);
    print_uconst("RESOLVE_NO_SYMLINKS", RESOLVE_NO_SYMLINKS, &first);
    print_uconst("RESOLVE_BENEATH", RESOLVE_BENEATH, &first);
    print_uconst("RESOLVE_IN_ROOT", RESOLVE_IN_ROOT, &first);

    /* fcntl */
    print_const("F_SETFD", F_SETFD, &first);
    print_const("F_GETFL", F_GETFL, &first);
    print_const("F_SETFL", F_SETFL, &first);
    print_const("FD_CLOEXEC", FD_CLOEXEC, &first);
    print_const("F_DUPFD_CLOEXEC", F_DUPFD_CLOEXEC, &first);

    /* errno */
    print_const("ENOENT", ENOENT, &first);
    print_const("EINTR", EINTR, &first);
    print_const("ENXIO", ENXIO, &first);
    print_const("EBADF", EBADF, &first);
    print_const("EAGAIN", EAGAIN, &first);
    print_const("EXDEV", EXDEV, &first);
    print_const("EISDIR", EISDIR, &first);
    print_const("ENOTDIR", ENOTDIR, &first);
    print_const("EINVAL", EINVAL, &first);
    print_const("ERANGE", ERANGE, &first);
    print_const("ENAMETOOLONG", ENAMETOOLONG, &first);
    print_const("ENOSYS", ENOSYS, &first);
    print_const("ELOOP", ELOOP, &first);
    print_const("EOPNOTSUPP", EOPNOTSUPP, &first);
    print_const("EALREADY", EALREADY, &first);
    print_const("EINPROGRESS", EINPROGRESS, &first);
    print_const("EISCONN", EISCONN, &first);
    print_const("ETIMEDOUT", ETIMEDOUT, &first);

    /* stat mode / dirent d_type */
    print_const("S_IFMT", S_IFMT, &first);
    print_const("S_IFREG", S_IFREG, &first);
    print_const("S_IFDIR", S_IFDIR, &first);
    print_const("S_IFLNK", S_IFLNK, &first);
    print_const("DT_UNKNOWN", DT_UNKNOWN, &first);
    print_const("DT_DIR", DT_DIR, &first);
    print_const("DT_REG", DT_REG, &first);
    print_const("DT_LNK", DT_LNK, &first);

    /* flock */
    print_const("LOCK_SH", LOCK_SH, &first);
    print_const("LOCK_EX", LOCK_EX, &first);
    print_const("LOCK_NB", LOCK_NB, &first);
    print_const("LOCK_UN", LOCK_UN, &first);

    /* poll */
    print_const("POLLIN", POLLIN, &first);
    print_const("POLLNVAL", POLLNVAL, &first);

    /* epoll / eventfd / timerfd */
    print_const("EPOLL_CLOEXEC", EPOLL_CLOEXEC, &first);
    print_const("EPOLL_CTL_ADD", EPOLL_CTL_ADD, &first);
    print_const("EPOLL_CTL_DEL", EPOLL_CTL_DEL, &first);
    print_const("EPOLL_CTL_MOD", EPOLL_CTL_MOD, &first);
    print_uconst("EPOLLIN", EPOLLIN, &first);
    print_uconst("EPOLLPRI", EPOLLPRI, &first);
    print_uconst("EPOLLOUT", EPOLLOUT, &first);
    print_uconst("EPOLLERR", EPOLLERR, &first);
    print_uconst("EPOLLHUP", EPOLLHUP, &first);
    print_uconst("EPOLLRDHUP", EPOLLRDHUP, &first);
    print_uconst("EPOLLONESHOT", EPOLLONESHOT, &first);
    print_const("EFD_CLOEXEC", EFD_CLOEXEC, &first);
    print_const("EFD_NONBLOCK", EFD_NONBLOCK, &first);
    print_const("TFD_CLOEXEC", TFD_CLOEXEC, &first);
    print_const("TFD_NONBLOCK", TFD_NONBLOCK, &first);

    /* clocks */
    print_const("CLOCK_REALTIME", CLOCK_REALTIME, &first);
    print_const("CLOCK_MONOTONIC", CLOCK_MONOTONIC, &first);
    print_const("CLOCK_PROCESS_CPUTIME_ID", CLOCK_PROCESS_CPUTIME_ID, &first);

    /* sysconf */
    print_const("_SC_NPROCESSORS_ONLN", _SC_NPROCESSORS_ONLN, &first);
    print_const("_SC_PAGESIZE", _SC_PAGESIZE, &first);

    /* futex */
    print_const("FUTEX_WAIT_PRIVATE", FUTEX_WAIT_PRIVATE, &first);
    print_const("FUTEX_WAKE_PRIVATE", FUTEX_WAKE_PRIVATE, &first);

    /* dlfcn */
    print_const("RTLD_NOW", RTLD_NOW, &first);
    print_const("RTLD_LOCAL", RTLD_LOCAL, &first);

    /* signal / wait */
    print_const("SIGKILL", SIGKILL, &first);
    print_const("WNOHANG", WNOHANG, &first);

    /* seek */
    print_const("SEEK_SET", SEEK_SET, &first);
    print_const("SEEK_CUR", SEEK_CUR, &first);
    print_const("SEEK_END", SEEK_END, &first);

    /* socket */
    print_const("AF_UNIX", AF_UNIX, &first);
    print_const("AF_INET", AF_INET, &first);
    print_const("AF_INET6", AF_INET6, &first);
    print_const("SOCK_STREAM", SOCK_STREAM, &first);
    print_const("SOCK_DGRAM", SOCK_DGRAM, &first);
    print_const("SOCK_CLOEXEC", SOCK_CLOEXEC, &first);
    print_const("SOL_SOCKET", SOL_SOCKET, &first);
    print_const("SO_ERROR", SO_ERROR, &first);
    print_const("SO_KEEPALIVE", SO_KEEPALIVE, &first);
    print_const("SO_RCVTIMEO", SO_RCVTIMEO, &first);
    print_const("SO_SNDTIMEO", SO_SNDTIMEO, &first);
    print_const("MSG_NOSIGNAL", MSG_NOSIGNAL, &first);
    print_const("TCP_KEEPIDLE", TCP_KEEPIDLE, &first);
    print_const("TCP_KEEPINTVL", TCP_KEEPINTVL, &first);
    print_const("TCP_KEEPCNT", TCP_KEEPCNT, &first);
    print_const("IP_ADD_MEMBERSHIP", IP_ADD_MEMBERSHIP, &first);
    print_const("IP_DROP_MEMBERSHIP", IP_DROP_MEMBERSHIP, &first);
    print_const("IP_MULTICAST_LOOP", IP_MULTICAST_LOOP, &first);
    print_const("IP_MULTICAST_TTL", IP_MULTICAST_TTL, &first);
    print_const("IPV6_JOIN_GROUP", IPV6_JOIN_GROUP, &first);
    print_const("IPV6_LEAVE_GROUP", IPV6_LEAVE_GROUP, &first);

    /* mmap / madvise */
    print_const("PROT_NONE", PROT_NONE, &first);
    print_const("PROT_READ", PROT_READ, &first);
    print_const("PROT_WRITE", PROT_WRITE, &first);
    print_const("MAP_PRIVATE", MAP_PRIVATE, &first);
    print_const("MAP_ANONYMOUS", MAP_ANONYMOUS, &first);
    print_const("MADV_DONTDUMP", MADV_DONTDUMP, &first);

    /* rlimit */
    print_const("RLIMIT_AS", RLIMIT_AS, &first);
    print_const("RLIMIT_CPU", RLIMIT_CPU, &first);
    print_const("RLIMIT_NOFILE", RLIMIT_NOFILE, &first);
    print_const("RLIMIT_FSIZE", RLIMIT_FSIZE, &first);

    /* syscalls */
    print_const("SYS_futex", SYS_futex, &first);
    print_const("SYS_openat2", SYS_openat2, &first);
    print_const("SYS_openat", SYS_openat, &first);
    print_const("SYS_newfstatat", SYS_newfstatat, &first);
    print_const("SYS_unlinkat", SYS_unlinkat, &first);
    print_const("SYS_mkdirat", SYS_mkdirat, &first);
    print_const("SYS_renameat", SYS_renameat, &first);
    print_const("SYS_readlinkat", SYS_readlinkat, &first);
    print_const("SYS_epoll_create1", SYS_epoll_create1, &first);
    print_const("SYS_epoll_ctl", SYS_epoll_ctl, &first);
    print_const("SYS_epoll_pwait", SYS_epoll_pwait, &first);
    print_const("SYS_ppoll", SYS_ppoll, &first);
    print_const("SYS_clone", SYS_clone, &first);
    print_const("SYS_eventfd2", SYS_eventfd2, &first);
    print_const("SYS_timerfd_create", SYS_timerfd_create, &first);
    print_const("SYS_timerfd_settime", SYS_timerfd_settime, &first);
    print_const("SYS_copy_file_range", SYS_copy_file_range, &first);
    print_const("SYS_sendfile", SYS_sendfile, &first);
    print_const("SYS_recvmmsg", SYS_recvmmsg, &first);
    print_const("SYS_pidfd_open", SYS_pidfd_open, &first);
    print_const("SYS_inotify_init1", SYS_inotify_init1, &first);
    print_const("SYS_inotify_add_watch", SYS_inotify_add_watch, &first);
    printf("\n  },\n");

    /* legacy syscall presence check */
    printf("  \"legacy_syscalls_present\": {");
    first = 1;
#ifdef SYS_open
    print_bool("SYS_open", 1, &first);
#else
    print_bool("SYS_open", 0, &first);
#endif
#ifdef SYS_stat
    print_bool("SYS_stat", 1, &first);
#else
    print_bool("SYS_stat", 0, &first);
#endif
#ifdef SYS_lstat
    print_bool("SYS_lstat", 1, &first);
#else
    print_bool("SYS_lstat", 0, &first);
#endif
#ifdef SYS_unlink
    print_bool("SYS_unlink", 1, &first);
#else
    print_bool("SYS_unlink", 0, &first);
#endif
#ifdef SYS_mkdir
    print_bool("SYS_mkdir", 1, &first);
#else
    print_bool("SYS_mkdir", 0, &first);
#endif
#ifdef SYS_epoll_create
    print_bool("SYS_epoll_create", 1, &first);
#else
    print_bool("SYS_epoll_create", 0, &first);
#endif
#ifdef SYS_epoll_wait
    print_bool("SYS_epoll_wait", 1, &first);
#else
    print_bool("SYS_epoll_wait", 0, &first);
#endif
#ifdef SYS_poll
    print_bool("SYS_poll", 1, &first);
#else
    print_bool("SYS_poll", 0, &first);
#endif
#ifdef SYS_fork
    print_bool("SYS_fork", 1, &first);
#else
    print_bool("SYS_fork", 0, &first);
#endif
    printf("\n  }\n}\n");
    return 0;
}
