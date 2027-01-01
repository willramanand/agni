# ADR-03: Android Runtime API Floor and Bionic Portability Policy

- **Status**: Accepted
- **Date**: 2027-01-01
- **Requirements**: `A1-05`, `A2-01..A2-08`, `A3-04`
- **Owners**: `@a2-runtime`, `@a1-targets`, `@qa-reviewer`

## Context

Android's Bionic C library exposes versioned symbols per API level, diverges from desktop glibc (`__errno` vs `__errno_location`, no `pthread_cancel`, no desktop shells/PTYs), and Android 15+ devices ship with 16 KB kernel page sizes alongside traditional 4 KB devices. Choosing an ambiguous API floor or allowing glibc assumptions to leak into runtime code causes silent load-time crashes (`dlopen` failures) on older or 16 KB devices.

## Decision

1. **API 28 Runtime Floor (`minSdk >= 28`)**:
   - Default API level for pure source checking (`agni check`) is **API 28** (Android 9 Pie), which provides stable `getrandom(2)`, `epoll`/`eventfd`/`timerfd`, Vulkan 1.1+ loader foundations, and modern Bionic POSIX semantics.
   - Packaged builds require an explicit `--android-api <N>` / `android.toml` `min_sdk`; conflicting API levels across CLI, project manifest, and runtime pack fail explicitly (`android_api_conflict`) with conflict origins.
   - Runtime packs record `min_api` in their normalized JSON inventory; consuming an app with `min_sdk < pack.min_api` is rejected before linking.
2. **Bionic-Only Runtime Shims & Remediation Isolation**:
   - Android-specific runtime implementations live in dedicated `runtime/android_*.c` shims selected by the Android runtime recipe (leaving remediation-guarded `runtime/args.c`, `runtime/crash.c`, `runtime/panic.c` untouched).
   - `runtime/os_random.c` checks `#if defined(__ANDROID__)` **before** `#elif defined(__linux__)`, uses NDK `<errno.h>` (`errno` macro, never `__errno_location`), handles `EINTR`, short reads, and zero-byte requests, and propagates real entropy failures rather than falling back to weak randomness.
3. **4 KB & 16 KB Page-Size Safety**:
   - Runtime separates allocation alignment, OS mapping granularity (`sysconf(_SC_PAGESIZE)`), and ELF load segment alignment (`-Wl,-z,max-page-size=16384`).
   - Zero hardcoded `4096` page assumptions are permitted in runtime allocators or mappings (`A2-03`).
4. **Explicit Library Session Lifecycle & Stdlib Matrix**:
   - Android native code has no process `main` and never relies on `JNI_OnUnload` for persistence.
   - Unsupported desktop stdlib APIs (process spawning, shells, desktop terminals) fail explicitly without contaminating unrelated links (`docs/android/stdlib-portability-matrix.md`).

## Consequences

- Every Android runtime pack is deterministic, PIC, Bionic-only, API-28-qualified, and 16 KB page-size compliant.
- Desktop and Linux GNU runtime packs remain byte-for-byte unchanged (`A2-01`).
