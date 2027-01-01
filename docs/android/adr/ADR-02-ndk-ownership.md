# ADR-02: Android NDK Ownership and Provider Separation

- **Status**: Accepted
- **Date**: 2027-01-01
- **Requirements**: `A1-04`, `A1-06`, `A1-07`, `ISO-02`, `B04`
- **Owners**: `@a1-targets`, `@env-controls`, `@qa-reviewer`

## Context

Agni desktop cross-compilation bundles custom Linux sysroots via `--target-sdk`. Android, however, ships an official side-by-side NDK containing Bionic headers, API-versioned stub libraries, Clang/LLD/LLVM binary tools, and `meta/abis.json` / `meta/platforms.json`. Re-bundling or mutating Google's NDK inside Agni's target SDK would cause licensing, bloat, and drift hazards, while conflating NDK discovery with Agni runtime packs would break independent upgrades.

## Decision

1. **Strict Separation of NDK vs. Agni Android Runtime Pack**:
   - The **Android NDK** is owned externally as an immutable side-by-side installation (pinned baseline: **NDK r30**, revision `30.0.16248370`, Clang 21.0.0, SHA-256 recorded in `evidence/android/toolchain-lock.json`).
   - The **Agni Android Runtime Pack** (`--target-sdk`) supplies ONLY Agni's deterministic PIC Bionic runtime archives (`O0`/`O2`, ordinary + traced, lazy math/wide-int/entropy members) and normalized JSON inventory.
2. **Deterministic Resolution Precedence**:
   - `ResolveAndroidProvider` resolves the NDK strictly in order: `--android-ndk <path>` -> `AGNI_ANDROID_NDK` -> pinned revision under Android SDK root (`<sdk>/ndk/<pinned-rev>`).
   - No implicit PATH scraping, no silent fallback to host LLVM `ld.lld` or host headers, and zero mutation of user-owned SDK directories (`ISO-02`).
3. **Structured Validation & Path Hygiene**:
   - Provider validation checks `source.properties`, `meta/abis.json`, `meta/platforms.json`, host prebuilt LLVM directory, Clang resource directory, `ld.lld`, `llvm-ar`, `llvm-nm`, `llvm-readelf`, sysroot, and API library directories.
   - Paths with spaces and Unicode characters are handled via argv execution and response files, never shell string concatenation.
4. **Shared-Only Doctor Probe & Fast Cache Keys**:
   - `TargetDoctor` probes Android using a shared-only PIC compile/link check (no `main`, no executable link) and emits a versioned capability schema separating `unprobed`, `installed`, `verified`, and `unsupported`.
   - Build identity and warm no-op keys stamp profile, ABI, API, header, NDK revision, and runtime pack manifest digest without walking the NDK tree on warm no-op (`B04` <= 5 ms p95).

## Consequences

- Windows and Linux hosts resolve pinned offline toolchains identically and reject bad overrides with typed reason codes (`android_ndk_missing`, `android_ndk_revision`, `android_runtime_missing`, `android_runtime_abi`).
- Host LLVM gaps (such as Windows LLVM 23.1.1 lacking `llvm-readelf.exe`) do not affect Android ELF verification because Android uses NDK's pinned `llvm-readelf`.
