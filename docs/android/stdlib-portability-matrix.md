# Agni Android Stdlib Portability Matrix (Phase A2: A2-05, A2-06, A2-08)

> Verified against **Android NDK r30 (`30.0.16248370`, Clang 21.0.0)**, targets `android-arm64` (`arm64-v8a`, `aarch64-linux-android28`) and `android-x64` (`x86_64`, `x86_64-linux-android28`), minimum API **28**.
> Desktop Windows, Linux GNU, and macOS paths are unchanged. `@target::os("linux")` remains desktop Linux only; Android uses `@target::os("android")` and is included in `@target::family("posix")`.

## Status Legend
- **Supported**: Pure Agni or Bionic API-28-verified implementation; no glibc-only symbols.
- **Restricted**: Works within Android app sandbox / private storage / explicit capability limits; documented failure modes returned as typed errors.
- **Unsupported**: Fails explicitly (`ENOSYS` / typed error / rejected link) without contaminating unrelated app links.
- **Platform-specific (non-Android)**: Desktop Windows/macOS/Linux-only APIs; excluded on Android builds via `@target::os(...)`.

## Complete Public Module Inventory (all 57 `stdlib/std/*.agni` modules)

| # | Module | Status | Reached Native Symbols (Android) | Android Implementation | Min API | Tests / Fixtures | Unsupported / Notes |
|---|--------|--------|----------------------------------|------------------------|---------|------------------|---------------------|
| 1 | `std::any` | Supported | none (pure Agni) | Pure Agni type erasure | 28 | Host & unit controls | — |
| 2 | `std::arch` | Supported | none (target intrinsics) | NEON/arm64 & SSE/x64 runtime checks via `cpu.c` | 28 | `android_abi_check.c` | No `--cpu=native` on Android; generic floor |
| 3 | `std::archive` | Supported | `zlib-ng` / `zstd` / `lz4` (optional, only if imported) | Pure Agni tar/zip framing + optional codecs | 28 | Vendor closure audit | No vendor archive linked unless imported |
| 4 | `std::atomic` | Supported | compiler atomics (lock-free / libatomic builtins) | LLVM C11 atomics + `builtins.a` | 28 | `a2_runtime_tests.c` | — |
| 5 | `std::build` | Supported | none (compile-time target predicates) | `@target::os("android")`, `@target::env("bionic")` | 28 | `a1_*` target tests | `os("linux")` is false on Android |
| 6 | `std::cell` | Supported | none (pure Agni) | Pure Agni interior mutability | 28 | Host & unit controls | — |
| 7 | `std::collection` | Supported | `agni_rt_os_random` (only for default `HashMap` key) | Pure Agni collections + lazy `os_random.o` | 28 | `a2_runtime_tests.c` | Programs without Map/random link no entropy member |
| 8 | `std::compress` | Supported (optional vendor) | `zlib-ng`, `lz4`, `zstd` (only if imported) | Opt-in compression bindings | 28 | Vendor closure audit | See Vendor Audit below; NDK build required for linking |
| 9 | `std::context` | Supported | `eventfd`, `close`, `read`, `write` | Bionic `eventfd` wakeup (`wake.agni`) | 28 | `a2_runtime_tests.c` | Uses `__errno()`, never `__errno_location()` |
| 10 | `std::crash` | Restricted | `dl_iterate_phdr`, `_Unwind_Backtrace`, `__android_log_write` | `runtime/android_log.c` + `android_panic_shim.c` | 28 | `a2_runtime_tests.c` | No Windows `dbghelp` minidump; preserves fatal `abort()` + ELF build ID |
| 11 | `std::crypto` | Supported (optional vendor) | `aws-lc`, `blake3`, `argon2` (only if imported) | Opt-in crypto; OS CSPRNG via `os_random.c` | 28 | Vendor closure audit | System CA roots differ on Android (prefer app/platform TLS) |
| 12 | `std::csv` | Supported | none (pure Agni) | Pure Agni parser/writer | 28 | Host & unit controls | `4096` in `csv.agni` is record-field limit, not page size |
| 13 | `std::diag` | Supported | `agni_android_log_write` (optional) | Pure Agni trace/metrics + Android diagnostic sink | 28 | `a2_runtime_tests.c` | Release builds strip sensitive payloads |
| 14 | `std::dylib` | Restricted | `dlopen`, `dlsym`, `dlclose`, `dlerror`, `__errno` | Bionic dynamic linker (`RTLD_NOW = 2`) | 28 | `android_abi_check.c` | Android namespace restrictions limit loading arbitrary system libs; hot-reload disabled for sandboxed apps |
| 15 | `std::encoding` | Supported | none (pure Agni) | Pure Agni base32/base64/hex/pem/escape | 28 | Host & unit controls | — |
| 16 | `std::env` | Restricted | `getenv`, `getcwd`, `chdir`, `agni_rt_args_*` | Bionic libc; library mode has no process argv | 28 | `a2_runtime_tests.c` | App library mode must not rely on CLI argv/env mutation |
| 17 | `std::ffi` | Supported | `malloc`, `free`, C ABI calls | LP64 Bionic ABI (`android_abi_check.c`) | 28 | `android_abi_check.c` | `char` is unsigned on arm64, signed on x64 |
| 18 | `std::flags` | Supported | none (pure Agni) | Pure Agni CLI flag parser | 28 | Host & unit controls | Primarily for host tools; usable pure in libraries |
| 19 | `std::fmt` | Supported | none (pure Agni) | Pure Agni formatting | 28 | Host & unit controls | — |
| 20 | `std::fs` | Restricted | `open`, `read`, `write`, `close`, `stat`, `lstat`, `fstat`, `fdatasync`, `opendir`, `readdir`, `closedir`, `unlink`, `rename`, `mkdir`, `rmdir`, `realpath`, `__errno` | Bionic POSIX ops on app-private dirs (`files/`, `cache/`) | 28 | `android_abi_check.c` | Shared storage / external files require SAF (`ContentResolver`) via `android-services`; no physical paths assumed for URIs |
| 21 | `std::hash` | Supported | none (pure Agni) | Pure Agni hashing & CRC32 | 28 | Host & unit controls | — |
| 22 | `std::hint` | Supported | none (compiler hints) | Pure Agni/LLVM hints | 28 | Host & unit controls | — |
| 23 | `std::http` | Restricted (optional vendor) | `llhttp`, `nghttp2`, `ngtcp2`, `curl`, `aws-lc` (only if imported) | Opt-in HTTP stack; requires Android `INTERNET` permission | 28 | Vendor closure audit | Not linked in apps that don't import it; Android apps typically prefer system network checks |
| 24 | `std::io` | Restricted | `read`, `write`, `close`, `isatty`, `__errno` | Bionic fd I/O; no stdin/TTY assumption | 28 | `a2_runtime_tests.c` | No interactive stdin/terminal assumptions in Android apps |
| 25 | `std::iter` | Supported | none (pure Agni) | Pure Agni iterators | 28 | Host & unit controls | — |
| 26 | `std::json` | Supported | none (pure Agni) | Pure Agni JSON document/reader/writer | 28 | Host & unit controls | — |
| 27 | `std::log` | Supported | `agni_android_log_write` (optional) | Bounded Logcat sink (`AGNI_ANDROID_LOG_MAX_BYTES = 1024`) | 28 | `a2_runtime_tests.c` | Sensitive payloads redacted in release (`[REDACTED]`) |
| 28 | `std::math` | Supported | `agni_math_*` (lazy `builtins.a`) | Correctly rounded LLVM libc + CORE-MATH (no libm dependency in math members) | 28 | `check_math_archive.py` / runtime-pack verify | 50 `agni_math_*` members (70 total lazy members in `builtins.a`); zero libm/errno/TLS/libc++ deps (`x86_64 -mno-sse4.2` lowers 192B copy to freestanding `memcpy` in 7 members) |
| 29 | `std::memory` | Supported | `malloc`, `free`, `posix_memalign`, `mmap`, `mprotect`, `munmap`, `sysconf` | Dynamic `sysconf(_SC_PAGESIZE)` (`39` on Bionic) | 28 | `a2_runtime_tests.c` | Zero hardcoded `4096` page size; 4 KB & 16 KB verified |
| 30 | `std::meta` | Supported | none (compile-time) | Compile-time reflection | 28 | Host & unit controls | — |
| 31 | `std::net` | Restricted | `socket`, `bind`, `listen`, `accept4`, `connect`, `send`, `recv`, `sendto`, `setsockopt`, `getsockopt`, `epoll_*`, `fcntl`, `__errno` | Bionic POSIX sockets; requires `INTERNET` permission | 28 | `android_abi_check.c` | DNS resolver config differs from desktop `/etc/resolv.conf`; `android-services` provides Connectivity callbacks |
| 32 | `std::ops` | Supported | none (pure Agni) | Pure Agni operator traits | 28 | Host & unit controls | — |
| 33 | `std::option` | Supported | none (pure Agni) | Pure Agni `Option<T>` | 28 | Host & unit controls | — |
| 34 | `std::os` | Restricted | `signal`, `sigaction`, `pipe2`, `clock_gettime`, `getpid`, `gettid` | Bionic signal/wait primitives; `std::os::systemd` & `std::os::windows` excluded | 28 | `android_abi_check.c` | `systemd` sd_notify & Windows COM/OLE/service are unsupported on Android |
| 35 | `std::panic` | Supported | `agni_panic`, `agni_android_log_panic_bridge`, `abort` | Fatal panic preserved; emits build ID + relative frames to Logcat | 28 | `a2_runtime_tests.c` | Never swallows fatal panics or returns from `agni_panic` |
| 36 | `std::path` | Supported | none (pure Agni) | POSIX `/` path rules (`@target::family("posix")`) | 28 | Host & unit controls | — |
| 37 | `std::process` | **Unsupported** | `agni_android_desktop_spawn_unsupported` (returns `-ENOSYS`) | Explicit error return (`ENOSYS = 38`) | 28 | Negative test (`a2_runtime_tests.c`) | Desktop process spawning, shell exec, and `posix_spawn` are forbidden/unsupported on Android app targets |
| 38 | `std::random` | Supported | `agni_rt_os_random` (`getrandom` / `/dev/urandom`, `errno` macro) | Lazy `os_random.o` in `builtins.a`; EINTR & short-read loops; real failure propagation | 28 | `a2_runtime_tests.c` | Never falls back to weak PRNG; never calls `__errno_location()` |
| 39 | `std::reflect` | Supported | none (pure Agni) | Pure Agni reflection metadata | 28 | Host & unit controls | — |
| 40 | `std::regex` | Supported | none (pure Agni) | Pure Agni regex engine | 28 | Host & unit controls | — |
| 41 | `std::result` | Supported | none (pure Agni) | Pure Agni `Result<T, E>` | 28 | Host & unit controls | — |
| 42 | `std::serial` | Supported | none (pure Agni) | Pure Agni serialization | 28 | Host & unit controls | `4096` is max number bytes limit, not page size |
| 43 | `std::shared` | Supported | compiler atomics | Pure Agni atomic refcount | 28 | Host & unit controls | — |
| 44 | `std::slice` | Supported | none (pure Agni) | Pure Agni slices & sort | 28 | Host & unit controls | — |
| 45 | `std::source` | Supported | none (pure Agni) | Compile-time source location | 28 | Host & unit controls | Release panic logs strip directory prefixes |
| 46 | `std::sql` | Restricted (optional vendor) | `sqlite` (only if imported) | Pure wire drivers + optional SQLite | 28 | Vendor closure audit | SQLite requires NDK-built archive when used; absent from unused apps |
| 47 | `std::string` | Supported | none (pure Agni) | Pure Agni UTF-8/UTF-16/Unicode | 28 | Host & unit controls | — |
| 48 | `std::sync` | Supported | `syscall(SYS_futex)`, `pthread_mutex_*`, `pthread_cond_*` | Bionic futex (`x64=202`, `arm64=98`) + pthreads | 28 | `a2_runtime_tests.c` | Verified `SYS_futex` against NDK r30 headers |
| 49 | `std::task` | Supported | `epoll_create1`, `epoll_ctl`, `epoll_wait`, `eventfd`, `timerfd_create`, `timerfd_settime`, `clock_gettime` | API-28 Bionic reactor (`runtime/android_reactor.c`) | 28 | `a2_runtime_tests.c` | `epoll_event` is 16 bytes on arm64, 12 bytes packed on x64 |
| 50 | `std::term` | **Unsupported** | `isatty`, `ioctl` (disabled / non-TTY) | Non-interactive fallback; returns unsupported/false | 28 | Negative check | Android apps have no interactive terminal / PTY / raw mode |
| 51 | `std::test` | Restricted | `agni_test_main` (host/standalone harness only) | Runs via host/instrumentation runner, not app `main` | 28 | `a2_runtime_tests.c` | Android apps use instrumentation test runner (`A5`) |
| 52 | `std::thread` | Supported | `pthread_create`, `pthread_join`, `pthread_setname_np`, `pthread_key_*`, `gettid`, `sysconf(_SC_NPROCESSORS_ONLN)` | `runtime/android_threads.c` bounded worker pool | 28 | `a2_runtime_tests.c` | No CPU affinity calls; `_SC_NPROCESSORS_ONLN = 97` (not glibc 84); clean TLS teardown |
| 53 | `std::time` | Supported | `clock_gettime(CLOCK_MONOTONIC / CLOCK_REALTIME)`, `localtime_r` | Overflow-safe monotonic deadlines + bundled tzdb | 28 | `a2_runtime_tests.c` | — |
| 54 | `std::toml` | Supported | none (pure Agni) | Pure Agni TOML parser/writer | 28 | Host & unit controls | — |
| 55 | `std::uuid` | Supported | `agni_rt_os_random` (only for v4/random UUIDs) | Pure Agni + lazy `os_random.o` | 28 | `a2_runtime_tests.c` | — |
| 56 | `std::verify` | Supported | none (pure Agni) | Pure Agni verification helpers | 28 | Host & unit controls | — |
| 57 | `std::xml` | Supported | none (pure Agni) | Pure Agni XML reader/writer/document | 28 | Host & unit controls | — |

## Bionic vs glibc Critical Differences (Verified with NDK r30 `_Static_assert`)

| Item | glibc (Linux GNU) | Bionic (Android API 28+) | Status |
|------|-------------------|--------------------------|--------|
| Thread-local `errno` slot | `__errno_location()` | `__errno()` (via `<errno.h>` `errno` macro) | Fixed in `os_random.c`, `android.agni`, `posix.agni`, and 8 stdlib sites |
| `sysconf(_SC_PAGESIZE)` | `30` | `39` (`0x27`) | Verified via `_Static_assert` in `runtime/android_abi_check.c` |
| `sysconf(_SC_NPROCESSORS_ONLN)` | `84` | `97` (`0x61`) | Verified via `_Static_assert` in `runtime/android_abi_check.c` |
| Plain `char` signedness | signed (x64), unsigned (arm64) | signed (x64), unsigned (arm64) | Verified via `_Static_assert` |
| `struct epoll_event` size/offset | 12/4 (x64), 16/8 (arm64) | 12/4 (x64), 16/8 (arm64) | Verified via `_Static_assert` |
| `struct stat` `st_mode` offset | 24 (x64), 16 (arm64) | 24 (x64), 16 (arm64) | Verified via `_Static_assert` |
| `struct addrinfo` field order | `ai_addr @ 24`, `ai_canonname @ 32` | **`ai_canonname @ 24`, `ai_addr @ 32`** (BSD order!) | Fixed in `stdlib/std/net/tcp.agni`; verified via NDK r30 `_Static_assert` |
| `O_DIRECTORY` | `0200000` (x64), `040000` (arm64) | `0200000` (x64), `040000` (arm64) | Verified via `_Static_assert` |
| `O_NOFOLLOW` | `0400000` (x64), `0100000` (arm64) | `0400000` (x64), `0100000` (arm64) | Verified via `_Static_assert` |
| `SYS_futex` | `202` (x64), `98` (arm64) | `202` (x64), `98` (arm64) | Verified via `_Static_assert` |
| `ELF PT_LOAD` segment align | 4096 / 65536 | **16384** (16 KB Android requirement) | Enforced in runtime pack & linker plan |
| Runtime OS page size | usually 4096 | dynamic via `sysconf(_SC_PAGESIZE)` (4 KB / 16 KB) | Zero hardcoded `4096` assumptions |
| Required system libs (`DT_NEEDED`) | `libc.so.6`, `libm.so.6`, `libgcc_s.so.1` | `libc.so`, `libdl.so`, `liblog.so`, `libm.so` | Never bundled; linked from NDK API-28 stubs |

## Vendor Archive Audit (A2-08)

| Vendor | License File Present | Purpose | Bundled in Base Runtime Pack? | Android Policy |
|--------|---------------------|---------|-------------------------------|----------------|
| `compiler-rt/builtins` | `third_party/compiler-rt/LICENSE.TXT` | int128, f16/bf16 libcalls | Lazy `builtins.a` (per-symbol) | NDK-built PIC; linked only if referenced |
| `llvm-libc` | `third_party/llvm-libc/LICENSE.TXT` | `agni_math_*` (f32/f64, fma) | Lazy `builtins.a` (per-symbol) | NDK-built PIC; zero libc/libm dependency |
| `core-math` | `third_party/core-math/LICENSE` | f64 hyperbolic/inverse math | Lazy `builtins.a` (per-symbol) | NDK-built PIC; zero libc/libm dependency |
| `argon2` | `third_party/vendor/argon2/LICENSE` | `std::crypto::kdf::argon2` | **No** | Opt-in only; requires NDK-built archive |
| `aws-lc` | `third_party/vendor/aws-lc/LICENSE` | `std::crypto`, TLS | **No** | Opt-in only; requires NDK-built archive |
| `blake3` | `third_party/vendor/blake3/LICENSE_A2` | `std::crypto::blake3` | **No** | Opt-in only; requires NDK-built archive |
| `c-ares` | `third_party/vendor/c-ares/LICENSE.md` | Async DNS (optional) | **No** | Opt-in only; absent from unused apps |
| `curl` | `third_party/vendor/curl/COPYING` | HTTP client (optional) | **No** | Opt-in only; absent from unused apps |
| `llhttp` | `third_party/vendor/llhttp/LICENSE` | HTTP/1 parser | **No** | Opt-in only; absent from unused apps |
| `lz4` | `third_party/vendor/lz4/LICENSE` | `std::compress::lz4` | **No** | Opt-in only; absent from unused apps |
| `nghttp2` | `third_party/vendor/nghttp2/COPYING` | HTTP/2 | **No** | Opt-in only; absent from unused apps |
| `ngtcp2` | `third_party/vendor/ngtcp2/COPYING` | HTTP/3 / QUIC | **No** | Opt-in only; absent from unused apps |
| `sqlite` | `third_party/vendor/sqlite/license.terms` | `std::sql` SQLite driver | **No** | Opt-in only; absent from unused apps |
| `zlib-ng` | `third_party/vendor/zlib-ng/LICENSE.md` | `std::compress::gzip` / zip | **No** | Opt-in only; absent from unused apps |
| `zstd` | `third_party/vendor/zstd/LICENSE` | `std::compress::zstd` | **No** | Opt-in only; absent from unused apps |
| `_bind_sys` | (minimal bindgen headers only) | Header parsing only | **No** | Never linked into any target binary |

> **Zero-contamination guarantee**: A minimal Android app (e.g., `kotlin-sample` or pure math/core library) pulls ONLY referenced panic/runtime symbols and lazy `builtins.a` members. It links **zero** vendor archives (`argon2`, `aws-lc`, `blake3`, `c-ares`, `curl`, `llhttp`, `lz4`, `nghttp2`, `ngtcp2`, `sqlite`, `zlib-ng`, `zstd`) and **zero** glibc symbols.

## Explicitly Unsupported Desktop APIs (A2-06)
- `std::process` (spawning subprocesses, shell execution, `posix_spawn` with `cwd`): returns `ENOSYS` explicitly on Android app targets without pulling desktop spawn symbols into unrelated binaries.
- `std::term` (raw terminal modes, TTY sizing): non-interactive fallback; returns unsupported/false on Android.
- `std::os::systemd`: Linux desktop only (`@target::os("linux")`).
- `std::os::windows` (`com`, `ole`, `bstr`, `eventlog`, `service`): Windows only (`@target::os("windows")`).
- `std::crash` desktop `dbghelp` minidumps: Windows only; Android uses `runtime/android_log.c` with ELF `NT_GNU_BUILD_ID` + `_Unwind_Backtrace` and preserves fatal `abort()`.
- Desktop CPU affinity (`pthread_setaffinity_np` / `sched_setaffinity`): never invoked by `runtime/android_threads.c`.
