# ADR-01: Android Target Identity and Predicate Isolation

- **Status**: Accepted
- **Date**: 2027-01-01
- **Requirements**: `A1-01`, `A1-02`, `A1-03`, `A1-05`
- **Owners**: `@a1-targets`, `@qa-reviewer`

## Context

Agni previously supported a six-profile desktop target matrix (`windows-x64`, `windows-arm64`, `linux-x64`, `linux-arm64`, `macos-x64`, `macos-arm64`) with fixed-capacity predicate tables and numerous desktop assumptions (`not(os("windows"))` implying desktop POSIX/glibc Linux, host-native `--cpu=native`, and executable linking). Adding Android must not silently activate desktop Linux GNU code paths or break any existing six-profile expectation.

## Decision

1. **Two First-Class Android Target Profiles** (expanding the canonical matrix to 8 profiles):
   - `android-arm64`: Android ABI `arm64-v8a`, Clang/LLVM triple `aarch64-linux-android<api>`, AAPCS64 LP64, `os="android"`, `env="bionic"`, `family="posix"`.
   - `android-x64`: Android ABI `x86_64`, Clang/LLVM triple `x86_64-linux-android<api>`, SysV LP64, `os="android"`, `env="bionic"`, `family="posix"`.
2. **Strict Predicate Isolation**:
   - `@target::os("linux")` remains **desktop Linux ONLY** and never matches Android.
   - `@target::os("android")` and `@target::env("bionic")` uniquely select Android declarations.
   - `@target::family("posix")` includes Android alongside Linux and macOS.
   - Predicate storage capacity is expanded beyond the legacy 5-value fixed cap.
   - All catchall branches (`not(os("windows"))`) and exhaustive target switches are audited so Android never falls through to glibc, XCB/Wayland, or desktop process/shell paths.
3. **ABI and Codegen Correctness**:
   - ARM64 reserves platform register `x18` (`+reserve-x18`) so LLVM codegen and compiler helpers never clobber Android's shadow call stack / platform register.
   - Data layout, plain `char` signedness, narrow scalar sign/zero extension, stack alignment, HFA/indirect returns, and TLS match the pinned Android NDK Clang ABI probes.
   - Portable generic CPU floor is enforced; `--cpu=native` and fast x64 codegen are rejected on Android targets.
4. **Offline Check & Object-Only Independence**:
   - Pure `agni check` and `--emit-obj` succeed with **zero NDK installed**.
   - Only header-dependent C interop and cross-linking fail with typed diagnostics (`android_ndk_missing`) when NDK roots are absent.

## Consequences

- Existing six desktop targets retain 100% identical predicate selection, ABI, and link behavior (`A1-08`).
- Any unsupported operation on Android (`run`, QEMU-user, standalone executable link, cross-toolchain PGO/LTO, unsupported sanitizers) fails early with typed reason codes (`android_operation_unsupported`, `android_runner_required`).
