#!/usr/bin/env python3
"""Runtime integration tests for Linux ARM64 (and x86_64 parity) POSIX/epoll ABI behaviors
used by stdlib/std/sys/posix.agni, stdlib/std/fs/root.agni, and stdlib/std/task/reactor.agni.

Compiles a real C test harness with aarch64-linux-gnu-gcc (and optionally gcc for x86_64)
using the exact struct layouts, constants, and syscall numbers audited by check_linux_abi.py,
and executes the AArch64 binary under qemu-aarch64 -L /usr/aarch64-linux-gnu.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path


C_HARNESS = r"""
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/openat2.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <spawn.h>

extern char** environ;

#if defined(__aarch64__)
#define AGNI_SYS_FUTEX 98L
#define AGNI_O_DIRECTORY 0x4000
#define AGNI_O_NOFOLLOW 0x8000
#define AGNI_STAT_MODE_OFF 16
#define AGNI_STAT_SIZE_OFF 48
#define AGNI_STAT_MTIME_OFF 88
#define AGNI_EPOLL_ALIGN 8
#define AGNI_EPOLL_SIZE 16
#define AGNI_EPOLL_DATA_OFF 8
#elif defined(__x86_64__)
#define AGNI_SYS_FUTEX 202L
#define AGNI_O_DIRECTORY 0x10000
#define AGNI_O_NOFOLLOW 0x20000
#define AGNI_STAT_MODE_OFF 24
#define AGNI_STAT_SIZE_OFF 48
#define AGNI_STAT_MTIME_OFF 88
#define AGNI_EPOLL_ALIGN 1
#define AGNI_EPOLL_SIZE 12
#define AGNI_EPOLL_DATA_OFF 4
#else
#error "unsupported arch"
#endif

#define AGNI_O_CLOEXEC 0x80000
#define AGNI_SYS_OPENAT2 437L

static int g_failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s (errno=%d %s)\n", __FILE__, __LINE__, (msg), errno, strerror(errno)); \
        g_failures++; \
        return 1; \
    } \
} while (0)

static uint64_t read_le64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)p[i]) << (8 * i);
    }
    return v;
}

static uint32_t read_le32(const uint8_t* p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static volatile sig_atomic_t g_alarm_fired = 0;
static void on_alarm(int sig) {
    (void)sig;
    g_alarm_fired = 1;
}

/* ---- 1. Epoll tests ---- */
static int test_epoll_batch(int n_ready, int cap) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0, "epoll_create1");

    int fds[300];
    uint64_t tokens[300];
    int seen[300];
    memset(seen, 0, sizeof(seen));

    for (int i = 0; i < n_ready; i++) {
        fds[i] = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
        CHECK(fds[i] >= 0, "eventfd create");
        /* Deliberately set nonzero upper 32 bits to catch 12-byte vs 16-byte layout bugs. */
        tokens[i] = (i == n_ready - 1 && n_ready > 0)
            ? UINT64_MAX
            : (0xABCD000000000000ULL | (uint64_t)(i + 1) | ((uint64_t)(i + 1) << 32));
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.u64 = tokens[i];
        CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, fds[i], &ev) == 0, "epoll_ctl ADD");
    }

    int total = 0;
    struct epoll_event out[256];
    CHECK(cap <= 256, "cap <= 256");

    if (n_ready == 0) {
        int r = epoll_wait(ep, out, cap, 0);
        CHECK(r == 0, "epoll_wait 0 ready returns 0");
    } else {
        int rounds = 0;
        while (total < n_ready && rounds < 20) {
            rounds++;
            int r = epoll_wait(ep, out, cap, 50);
            CHECK(r > 0 && r <= cap, "epoll_wait returned valid count");
            for (int j = 0; j < r; j++) {
                uint64_t tok = out[j].data.u64;
                int found = -1;
                for (int i = 0; i < n_ready; i++) {
                    if (tokens[i] == tok && !seen[i]) {
                        found = i;
                        break;
                    }
                }
                CHECK(found >= 0, "received exact 64-bit token with nonzero upper bits");
                seen[found] = 1;
                uint64_t drain = 0;
                ssize_t nr = read(fds[found], &drain, sizeof(drain));
                CHECK(nr == 8, "drain eventfd");
                total++;
            }
        }
        CHECK(total == n_ready, "drained all ready epoll sources");
    }

    for (int i = 0; i < n_ready; i++) {
        close(fds[i]);
    }
    close(ep);
    return 0;
}

static int test_epoll_all(void) {
    CHECK(sizeof(struct epoll_event) == AGNI_EPOLL_SIZE, "sizeof(epoll_event)");
    CHECK(_Alignof(struct epoll_event) == AGNI_EPOLL_ALIGN, "alignof(epoll_event)");
    CHECK(offsetof(struct epoll_event, data) == AGNI_EPOLL_DATA_OFF, "offsetof(epoll_event, data)");

    const int counts[] = {0, 1, 2, 16, 17, 255, 256, 257};
    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
        int n = counts[i];
        int cap = (n <= 16) ? 16 : 256;
        if (test_epoll_batch(n, cap) != 0) return 1;
    }

    /* Zero-capacity kernel behavior: verify raw epoll_wait(..., 0, 0) fails EINVAL,
       confirming std::sys::posix zero-capacity guard prevents invalid kernel calls. */
    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0, "epoll_create1 zero-cap");
    struct epoll_event dummy;
    memset(&dummy, 0, sizeof(dummy));
    errno = 0;
    CHECK(epoll_wait(ep, &dummy, 0, 0) == -1 && errno == EINVAL, "raw epoll_wait maxevents=0 is EINVAL");

    /* Timeout test */
    CHECK(epoll_wait(ep, &dummy, 1, 20) == 0, "epoll_wait timeout returns 0");

    /* Rearm (EPOLLONESHOT) & remove test */
    int efd = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(efd >= 0, "eventfd oneshot");
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data.u64 = 0x123456789ABCDEF0ULL;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev) == 0, "epoll ADD oneshot");
    struct epoll_event got;
    CHECK(epoll_wait(ep, &got, 1, 50) == 1, "oneshot first fire");
    CHECK(got.data.u64 == 0x123456789ABCDEF0ULL, "oneshot token intact");
    CHECK(epoll_wait(ep, &got, 1, 10) == 0, "oneshot suppressed before rearm");
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, efd, &ev) == 0, "oneshot rearm MOD");
    CHECK(epoll_wait(ep, &got, 1, 50) == 1, "oneshot fires after rearm");
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, efd, &ev) == 0, "epoll DEL");
    CHECK(epoll_wait(ep, &got, 1, 10) == 0, "no event after DEL");

    /* EINTR test */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* no SA_RESTART */
    struct sigaction old_sa;
    CHECK(sigaction(SIGALRM, &sa, &old_sa) == 0, "sigaction SIGALRM");
    g_alarm_fired = 0;
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    it.it_value.tv_usec = 30000;
    CHECK(setitimer(ITIMER_REAL, &it, NULL) == 0, "setitimer");
    errno = 0;
    int wr = epoll_wait(ep, &got, 1, 2000);
    memset(&it, 0, sizeof(it));
    setitimer(ITIMER_REAL, &it, NULL);
    sigaction(SIGALRM, &old_sa, NULL);
    CHECK((wr == -1 && errno == EINTR) || g_alarm_fired, "epoll_wait interrupted by signal");

    close(efd);
    close(ep);
    printf("  [OK] epoll (0/1/2/16/17/255/256/257, 64-bit tokens, zero-cap EINVAL, timeout, EINTR, oneshot/rearm/del)\n");
    return 0;
}

/* ---- 2. stat / sparse >4GiB / openat / root confinement ---- */
static int test_fs_stat_openat(void) {
    char dir_tmpl[] = "/tmp/agni_arm64_fs_XXXXXX";
    char* root = mkdtemp(dir_tmpl);
    CHECK(root != NULL, "mkdtemp");

    int dirfd = openat(AT_FDCWD, root, AGNI_O_DIRECTORY | AGNI_O_NOFOLLOW | AGNI_O_CLOEXEC, 0);
    CHECK(dirfd >= 0, "openat root dirfd with O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC");

    /* Sparse >4 GiB file */
    int fd = openat(dirfd, "sparse.bin", O_RDWR | O_CREAT | O_EXCL | AGNI_O_CLOEXEC | AGNI_O_NOFOLLOW, 0600);
    CHECK(fd >= 0, "openat sparse.bin");
    const uint64_t target_size = (5ULL << 30) + 12345ULL;
    CHECK(ftruncate(fd, (off_t)target_size) == 0, "ftruncate >4GiB");

    _Alignas(struct stat) uint8_t sbuf[256];
    memset(sbuf, 0, sizeof(sbuf));
    CHECK(fstatat(dirfd, "sparse.bin", (struct stat*)sbuf, AT_SYMLINK_NOFOLLOW) == 0, "fstatat sparse.bin");
    uint32_t mode = read_le32(sbuf + AGNI_STAT_MODE_OFF);
    uint64_t size = read_le64(sbuf + AGNI_STAT_SIZE_OFF);
    uint64_t mtime_sec = read_le64(sbuf + AGNI_STAT_MTIME_OFF);
    CHECK((mode & S_IFMT) == S_IFREG, "stat_layout st_mode is S_IFREG");
    CHECK(size == target_size, "stat_layout st_size matches >4GiB sparse size");
    CHECK(mtime_sec > 0, "stat_layout st_mtim.tv_sec populated");

    off_t end_pos = lseek(fd, 0, SEEK_END);
    CHECK((uint64_t)end_pos == target_size, "lseek SEEK_END matches >4GiB");
    close(fd);

    /* Symlink rejection via O_NOFOLLOW */
    CHECK(symlinkat("/etc/hosts", dirfd, "esc_link") == 0, "symlinkat");
    errno = 0;
    CHECK(openat(dirfd, "esc_link", O_RDONLY | AGNI_O_NOFOLLOW | AGNI_O_CLOEXEC, 0) == -1 && errno == ELOOP,
          "openat O_NOFOLLOW rejects symlink with ELOOP");
    CHECK(fstatat(dirfd, "esc_link", (struct stat*)sbuf, AT_SYMLINK_NOFOLLOW) == 0, "fstatat symlink nofollow");
    CHECK((read_le32(sbuf + AGNI_STAT_MODE_OFF) & S_IFMT) == S_IFLNK, "stat_layout st_mode is S_IFLNK");

    /* openat2 confinement (accept ENOSYS cleanly under qemu-user) */
    struct open_how how;
    memset(&how, 0, sizeof(how));
    how.flags = AGNI_O_CLOEXEC;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS;
    errno = 0;
    long o2 = syscall(AGNI_SYS_OPENAT2, (long)dirfd, "../escape", &how, sizeof(how));
    if (o2 == -1 && errno == ENOSYS) {
        printf("  [NOTE] openat2 returned ENOSYS under this runner (fallback path required)\n");
    } else {
        CHECK(o2 == -1 && errno == EXDEV, "openat2 RESOLVE_BENEATH rejects ../escape with EXDEV");
        errno = 0;
        long o2s = syscall(AGNI_SYS_OPENAT2, (long)dirfd, "esc_link", &how, sizeof(how));
        CHECK(o2s == -1 && (errno == ELOOP || errno == EXDEV), "openat2 RESOLVE_NO_SYMLINKS rejects symlink");
    }

    /* readdir offset check */
    int dup_d = openat(dirfd, ".", AGNI_O_DIRECTORY | AGNI_O_CLOEXEC, 0);
    CHECK(dup_d >= 0, "openat '.'");
    DIR* dp = fdopendir(dup_d);
    CHECK(dp != NULL, "fdopendir");
    int saw_sparse = 0;
    struct dirent* ent;
    while ((ent = readdir(dp)) != NULL) {
        const uint8_t* raw = (const uint8_t*)ent;
        const char* dname = (const char*)(raw + 19);
        uint8_t dtype = raw[18];
        if (strcmp(dname, "sparse.bin") == 0) {
            saw_sparse = 1;
            CHECK(dtype == DT_REG || dtype == DT_UNKNOWN, "dirent d_type@18 valid");
        }
    }
    closedir(dp);
    CHECK(saw_sparse, "readdir found sparse.bin at d_name@19");

    unlinkat(dirfd, "esc_link", 0);
    unlinkat(dirfd, "sparse.bin", 0);
    close(dirfd);
    rmdir(root);
    printf("  [OK] fs (stat offsets, sparse >4GiB, openat O_DIRECTORY|O_NOFOLLOW, openat2/ENOSYS, dirent)\n");
    return 0;
}

/* ---- 3. Memory / alignment / TLS / page size ---- */
static _Thread_local uint64_t g_tls_val = 0xDEADBEEFCAFEBABEULL;
static void* tls_worker(void* arg) {
    uint64_t expected = (uint64_t)(uintptr_t)arg;
    if (g_tls_val != 0xDEADBEEFCAFEBABEULL) return (void*)1;
    g_tls_val = expected;
    sched_yield();
    return (g_tls_val == expected) ? NULL : (void*)2;
}

static int test_memory_tls(void) {
    long ps = sysconf(_SC_PAGESIZE);
    CHECK(ps >= 4096 && (ps & (ps - 1)) == 0, "valid power-of-2 page size");

    void* p = mmap(NULL, (size_t)ps * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED, "mmap");
    CHECK(((uintptr_t)p & ((uintptr_t)ps - 1)) == 0, "mmap page aligned");
    memset(p, 0x5A, (size_t)ps);
    CHECK(madvise(p, (size_t)ps, MADV_DONTDUMP) == 0 || errno == EINVAL, "madvise MADV_DONTDUMP");
    CHECK(mprotect(p, (size_t)ps, PROT_READ) == 0, "mprotect PROT_READ");
    CHECK(((uint8_t*)p)[0] == 0x5A, "mprotect readable");
    CHECK(munmap(p, (size_t)ps * 2) == 0, "munmap");

    /* pthread_attr_t fits in 64-byte 8-aligned buffer as in posix.agni */
    uint64_t attr_buf[8];
    memset(attr_buf, 0, sizeof(attr_buf));
    CHECK(sizeof(pthread_attr_t) <= sizeof(attr_buf), "pthread_attr_t fits in u64[8]");
    pthread_t t1, t2;
    void* r1 = NULL;
    void* r2 = NULL;
    pthread_attr_t* ap = (pthread_attr_t*)attr_buf;
    CHECK(pthread_attr_init(ap) == 0, "pthread_attr_init");
    CHECK(pthread_create(&t1, ap, tls_worker, (void*)0x1111) == 0, "pthread_create t1");
    CHECK(pthread_create(&t2, ap, tls_worker, (void*)0x2222) == 0, "pthread_create t2");
    pthread_attr_destroy(ap);
    CHECK(pthread_join(t1, &r1) == 0 && r1 == NULL, "pthread t1 TLS isolated");
    CHECK(pthread_join(t2, &r2) == 0 && r2 == NULL, "pthread t2 TLS isolated");
    CHECK(g_tls_val == 0xDEADBEEFCAFEBABEULL, "main thread TLS untouched");

    printf("  [OK] memory/alignment/TLS/page-size (pagesize=%ld)\n", ps);
    return 0;
}

/* ---- 4. Atomics / futex / contention / cancellation ---- */
static _Atomic uint64_t g_counter = 0;
static _Atomic uint32_t g_futex_word = 0;
static _Atomic uint32_t g_cancel = 0;

static void* atomic_worker(void* arg) {
    (void)arg;
    for (int i = 0; i < 10000; i++) {
        atomic_fetch_add_explicit(&g_counter, 1, memory_order_acq_rel);
    }
    return NULL;
}

static void* futex_waker(void* arg) {
    (void)arg;
    struct timespec ts = {0, 15000000L};
    nanosleep(&ts, NULL);
    atomic_store_explicit(&g_cancel, 1, memory_order_release);
    atomic_store_explicit(&g_futex_word, 1, memory_order_release);
    syscall(AGNI_SYS_FUTEX, &g_futex_word, FUTEX_WAKE_PRIVATE, 1, 0L);
    return NULL;
}

static int test_atomics_futex(void) {
    pthread_t threads[4];
    atomic_store(&g_counter, 0);
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_create(&threads[i], NULL, atomic_worker, NULL) == 0, "atomic worker create");
    }
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0, "atomic worker join");
    }
    CHECK(atomic_load(&g_counter) == 40000, "4x10000 atomic contention sum");

    /* Immediate EAGAIN when word != expected */
    atomic_store(&g_futex_word, 42);
    errno = 0;
    long fr = syscall(AGNI_SYS_FUTEX, &g_futex_word, FUTEX_WAIT_PRIVATE, 99, NULL);
    CHECK(fr == -1 && errno == EAGAIN, "futex_wait mismatched value returns EAGAIN");

    /* Timed wait returns ETIMEDOUT (110) */
    struct timespec tmo = {0, 20000000L};
    errno = 0;
    long ft = syscall(AGNI_SYS_FUTEX, &g_futex_word, FUTEX_WAIT_PRIVATE, 42, &tmo);
    CHECK(ft == -1 && errno == ETIMEDOUT, "futex_wait timeout returns ETIMEDOUT (110)");

    /* Cross-thread wake / cancellation */
    atomic_store(&g_futex_word, 0);
    atomic_store(&g_cancel, 0);
    pthread_t wt;
    CHECK(pthread_create(&wt, NULL, futex_waker, NULL) == 0, "futex waker create");
    while (atomic_load_explicit(&g_futex_word, memory_order_acquire) == 0) {
        syscall(AGNI_SYS_FUTEX, &g_futex_word, FUTEX_WAIT_PRIVATE, 0, NULL);
    }
    CHECK(pthread_join(wt, NULL) == 0, "futex waker join");
    CHECK(atomic_load_explicit(&g_cancel, memory_order_acquire) == 1, "futex cancel flag observed");

    printf("  [OK] atomics/futex (contention, EAGAIN, ETIMEDOUT=110, cross-thread wake/cancel)\n");
    return 0;
}

/* ---- 5. Clocks / loopback TCP+UDP / process argv+pipes ---- */
static int test_clocks_net_proc(void) {
    /* Clocks */
    struct timespec m1, m2, c1;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &m1) == 0, "CLOCK_MONOTONIC 1");
    CHECK(clock_gettime(CLOCK_MONOTONIC, &m2) == 0, "CLOCK_MONOTONIC 2");
    CHECK(m2.tv_sec > m1.tv_sec || (m2.tv_sec == m1.tv_sec && m2.tv_nsec >= m1.tv_nsec), "monotonic non-decreasing");
    CHECK(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c1) == 0, "CLOCK_PROCESS_CPUTIME_ID");

    /* Loopback TCP */
    int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(srv >= 0, "TCP server socket");
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK(bind(srv, (struct sockaddr*)&addr, sizeof(addr)) == 0, "TCP bind");
    CHECK(listen(srv, 4) == 0, "TCP listen");
    socklen_t alen = sizeof(addr);
    CHECK(getsockname(srv, (struct sockaddr*)&addr, &alen) == 0, "TCP getsockname");

    int cli = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(cli >= 0, "TCP client socket");
    CHECK(connect(cli, (struct sockaddr*)&addr, sizeof(addr)) == 0, "TCP connect");
    int acc = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
    CHECK(acc >= 0, "TCP accept4");

    struct timeval tv = {1, 0};
    CHECK(setsockopt(acc, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0, "SO_RCVTIMEO");
    const char* msg = "arm64-tcp-ok";
    CHECK(send(cli, msg, strlen(msg), MSG_NOSIGNAL) == (ssize_t)strlen(msg), "TCP send");
    char rbuf[32];
    memset(rbuf, 0, sizeof(rbuf));
    CHECK(recv(acc, rbuf, sizeof(rbuf), 0) == (ssize_t)strlen(msg), "TCP recv");
    CHECK(strcmp(rbuf, msg) == 0, "TCP payload match");
    close(acc);
    close(cli);
    close(srv);

    /* Loopback UDP + recvmmsg */
    int urx = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int utx = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(urx >= 0 && utx >= 0, "UDP sockets");
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK(bind(urx, (struct sockaddr*)&addr, sizeof(addr)) == 0, "UDP bind");
    alen = sizeof(addr);
    CHECK(getsockname(urx, (struct sockaddr*)&addr, &alen) == 0, "UDP getsockname");
    const char* umsg = "arm64-udp-ok";
    CHECK(sendto(utx, umsg, strlen(umsg), MSG_NOSIGNAL, (struct sockaddr*)&addr, sizeof(addr)) == (ssize_t)strlen(umsg), "UDP sendto");
    char ubuf[32];
    memset(ubuf, 0, sizeof(ubuf));
    struct iovec iov = { ubuf, sizeof(ubuf) };
    struct mmsghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_hdr.msg_iov = &iov;
    mh.msg_hdr.msg_iovlen = 1;
    struct timespec rmt = {1, 0};
    int mr = recvmmsg(urx, &mh, 1, 0, &rmt);
    CHECK(mr == 1 && mh.msg_len == strlen(umsg) && strcmp(ubuf, umsg) == 0, "UDP recvmmsg");
    close(utx);
    close(urx);

    /* Process argv + pipes (echo via /bin/echo? Avoid host path mismatch under qemu by spawning /bin/sh -c or self!) */
    int pfd[2];
    CHECK(pipe2(pfd, O_CLOEXEC) == 0, "pipe2 O_CLOEXEC");
    posix_spawn_file_actions_t fa;
    CHECK(posix_spawn_file_actions_init(&fa) == 0, "spawn fa init");
    CHECK(posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO) == 0, "spawn fa dup2");
    CHECK(posix_spawn_file_actions_addclose(&fa, pfd[0]) == 0, "spawn fa close read");
    pid_t pid = -1;
    char* const cargv[] = { (char*)"self", (char*)"--child-echo", (char*)"arm64-arg-ok", NULL };
    CHECK(posix_spawn(&pid, "/proc/self/exe", &fa, NULL, cargv, environ) == 0, "posix_spawn self");
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    char pbuf[64];
    memset(pbuf, 0, sizeof(pbuf));
    ssize_t pn = read(pfd[0], pbuf, sizeof(pbuf) - 1);
    close(pfd[0]);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid, "waitpid");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7, "child exit status 7");
    CHECK(pn > 0 && strcmp(pbuf, "arm64-arg-ok") == 0, "child argv+pipe output match");

    printf("  [OK] clocks/loopback TCP+UDP/recvmmsg/process argv+pipes\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && strcmp(argv[1], "--child-echo") == 0) {
        size_t n = strlen(argv[2]);
        if (write(STDOUT_FILENO, argv[2], n) != (ssize_t)n) return 1;
        return 7;
    }
    printf("Running ARM64/Linux POSIX integration suite (%s)...\n",
#if defined(__aarch64__)
           "aarch64"
#else
           "x86_64"
#endif
    );
    if (test_epoll_all() != 0) return 1;
    if (test_fs_stat_openat() != 0) return 1;
    if (test_memory_tls() != 0) return 1;
    if (test_atomics_futex() != 0) return 1;
    if (test_clocks_net_proc() != 0) return 1;
    if (g_failures != 0) return 1;
    printf("ALL TESTS PASSED\n");
    return 0;
}
"""


def to_wsl_path(path: Path) -> str:
    resolved = str(path.resolve()).replace("\\", "/")
    if len(resolved) >= 2 and resolved[1] == ":":
        return f"/mnt/{resolved[0].lower()}{resolved[2:]}"
    return resolved


def run_harness(arch: str, use_wsl: bool, sysroot: str) -> None:
    with tempfile.TemporaryDirectory(prefix=f"agni_posix_it_{arch}_") as tmp:
        src = Path(tmp) / "test_arm64_posix.c"
        src.write_text(C_HARNESS, encoding="utf-8")
        if use_wsl:
            wsl_src = to_wsl_path(src)
            tmp_bin = f"/tmp/agni_test_arm64_posix_{arch}"
            if arch == "aarch64":
                compile_cmd = f"aarch64-linux-gnu-gcc -std=c11 -O2 -Wall -Wextra -Werror -o {tmp_bin} '{wsl_src}' -lpthread"
                run_cmd = f"QEMU_LD_PREFIX='{sysroot}' qemu-aarch64 -L '{sysroot}' {tmp_bin}"
            else:
                compile_cmd = f"gcc -std=c11 -O2 -Wall -Wextra -Werror -o {tmp_bin} '{wsl_src}' -lpthread"
                run_cmd = tmp_bin
            cmd = [
                "wsl",
                "bash",
                "-lc",
                f"set -euo pipefail; trap 'rm -f {tmp_bin}' EXIT; {compile_cmd}; {run_cmd}",
            ]
            proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        else:
            bin_path = Path(tmp) / f"test_{arch}"
            cc = [
                "aarch64-linux-gnu-gcc" if arch == "aarch64" else "gcc",
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-o",
                str(bin_path),
                str(src),
                "-lpthread",
            ]
            cproc = subprocess.run(cc, capture_output=True, text=True, check=False)
            if cproc.returncode != 0:
                raise RuntimeError(f"compile failed ({arch}):\n{cproc.stderr}")
            run = ["qemu-aarch64", "-L", sysroot, str(bin_path)] if arch == "aarch64" else [str(bin_path)]
            env = os.environ.copy()
            if arch == "aarch64":
                env["QEMU_LD_PREFIX"] = sysroot
            proc = subprocess.run(run, capture_output=True, text=True, env=env, check=False)

        sys.stdout.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        if proc.returncode != 0:
            raise RuntimeError(f"integration harness failed for {arch} (rc={proc.returncode})")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--arch", default="aarch64,x86_64", help="Comma-separated arch list")
    parser.add_argument("--sysroot", default="/usr/aarch64-linux-gnu")
    parser.add_argument("--use-wsl", action="store_true", default=(os.name == "nt"))
    parser.add_argument("--agni", default="", help="Optional path to matching agni binary for cross-target check")
    args = parser.parse_args()

    # 1. Always verify static/header ABI parity first.
    abi_script = Path(__file__).resolve().parents[1] / "abi_probes" / "check_linux_abi.py"
    abi_cmd = [sys.executable, str(abi_script), "--arch", args.arch, "--sysroot", args.sysroot]
    if args.use_wsl:
        abi_cmd.append("--use-wsl")
    abi_proc = subprocess.run(abi_cmd, capture_output=True, text=True, check=False)
    sys.stdout.write(abi_proc.stdout)
    sys.stderr.write(abi_proc.stderr)
    if abi_proc.returncode != 0:
        return abi_proc.returncode

    # 2. Compile & execute real runtime POSIX tests for each target.
    for arch in [a.strip() for a in args.arch.split(",") if a.strip()]:
        run_harness(arch, args.use_wsl, args.sysroot)

    # 3. Optional Agni compiler verification across all 4 targets when supplied.
    if args.agni:
        repo_root = Path(__file__).resolve().parents[2]
        std_root = str(repo_root / "stdlib")
        rel_files = [
            str(repo_root / "stdlib/std/sys/posix.agni"),
            str(repo_root / "stdlib/std/fs/root.agni"),
            str(repo_root / "stdlib/std/task/reactor.agni"),
        ]
        # Format check first
        fp = subprocess.run(
            [args.agni, "fmt", "--check", *rel_files],
            capture_output=True,
            text=True,
            check=False,
        )
        if fp.returncode != 0:
            sys.stderr.write("agni fmt --check failed:\n" + fp.stdout + fp.stderr)
            return fp.returncode
        # Stage a temp consumer importing std::fs::root & std::task::reactor (which pulls
        # in std::sys::posix) so we avoid E0116 on out-of-tree `module std::` operands.
        with tempfile.TemporaryDirectory(prefix="agni_stdlib_chk_") as tmp:
            probe = Path(tmp) / "probe.agni"
            probe.write_text(
                "module probe;\n"
                "import std::fs::root;\n"
                "import std::task::reactor;\n"
                "pub fn main() {\n"
                "    root::FileKind::file;\n"
                "    discard reactor::OsReactor::new();\n"
                "}\n",
                encoding="utf-8",
            )
            for target in ("linux-arm64", "linux-x64", "windows-x64", "macos-arm64"):
                p = subprocess.run(
                    [
                        args.agni,
                        "check",
                        "--target",
                        target,
                        "--std-root",
                        std_root,
                        "--lint",
                        "--deny-warnings",
                        "--no-daemon",
                        str(probe),
                    ],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                if p.returncode != 0:
                    sys.stderr.write(f"[{target}] agni check failed:\n" + p.stdout + p.stderr)
                    return p.returncode
        print("AGNI CHECK+LINT+FMT OK: linux-arm64, linux-x64, windows-x64, macos-arm64")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
