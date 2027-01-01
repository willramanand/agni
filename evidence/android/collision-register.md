# Android Platform Collision Register

Requirement: `ISO-03` (shared path, symbol, owner, remediation packet, and integration boundary register).

## Isolated Worktrees & Base SHAs

| Repo | Path | Branch | Base SHA | Upstream / Remediation Status |
| --- | --- | --- | --- | --- |
| Agni | `C:\repos\android-work\agni` | `feat-android-platform` | `c010017ad7a1dd35f4318eb481f5227217f71c46` | Active clean baseline; isolated from all remediation worktrees |
| Agni Packages | `C:\repos\android-work\agni-packages` | `feat-android-platform` | `5e70f89d6497426c8a66192a32f06f55aa62533e` | Active clean baseline; isolated from `refactor-weft-controllers` & `master` |
| State root | `C:\repos\android-work\state\` | n/a | n/a | Isolated `gradle`, `cache`, `emulator`, `evidence`, `sdk`, `out`, `build-base` |

## Read-Only Remediation Branch Audit

Inspected via read-only `git -C C:\repos\cairn`:

| Branch | Head SHA | Merge-base w/ `c010017ad` | Ahead / Behind | Three-dot file count | Notes |
| --- | --- | --- | --- | --- | --- |
| `fix-native-audit-remediation` | `35e07f4589318c0fc036b2a52ef95ef29980de22` | `c010017ad` | `+2 / -0` | 146 | `64703a8f9` (Wave 1 harness/runner/bench/probe), `35e07f458` (Wave 2A compiler/borrow/runtime/IR/partition) |
| `fix-stdlib-audit-remediation` | `ccc63c30730e5f84e7ead2b71208ad984a35706c` | `ccc63c307` | `+0 / -43` | 0 | Fully contained in base `c010017ad`; zero forward remediation divergence |

## Direct Collisions & Guarded Boundaries (`fix-native-audit-remediation` vs Android Lanes)

| Path | Android Owner | Remediation Status (`fix-native-audit-remediation`) | Collision Class | Mitigation / Integration Prerequisite |
| --- | --- | --- | --- | --- |
| `docs/architecture/compiler-sources.csv` | `@a1-targets` (sole Android registrar) | Modified (Wave 2A) | **DIRECT** | Append-only sorted row additions on `feat-android-platform`; reconcile cleanly when merging against cleared remediation SHA (`ISO-05`) |
| `tests/TargetModelTests.cpp` | Do NOT edit in Android | Modified (Wave 1/2A) | **GUARDED** | `@a1-targets` writes Android 8-profile/target-model tests under `tests/android/a1_*` instead of editing `tests/TargetModelTests.cpp` |
| `tests/RuntimeEmbedTests.cpp` | Do NOT edit in Android | Modified (Wave 1/2A) | **GUARDED** | `@a2-runtime` writes Android runtime pack tests under `tests/android/a2_*` |
| `tests/CAbiProbeTests.cpp` | Do NOT edit in Android | Modified (Wave 1/2A) | **GUARDED** | `@env-controls` / `@a2-runtime` write Android ABI probes under `tools/android/probes/` and `tests/android/a2_*` |
| `runtime/args.c` | Do NOT edit in Android | Modified (Wave 2A) | **GUARDED** | `@a2-runtime` keeps Bionic shims in `runtime/android_*.c` selected by Android runtime recipe |
| `runtime/crash.c` | Do NOT edit in Android | Modified (Wave 2A) | **GUARDED** | `@a2-runtime` isolates Android logcat/symbolized crash sink in `runtime/android_*.c` |
| `runtime/panic.c` | Do NOT edit in Android | Modified (Wave 2A) | **GUARDED** | `@a2-runtime` does not touch `runtime/panic.c`; keeps Android-specific hooks separate |
| `src/Daemon.cpp`, `src/Daemon.hpp` | Do NOT edit in Android | Modified (Wave 1/2A) | **GUARDED** | `@a1-targets` updates `src/driver/DaemonRequest.*` & `src/driver/BuildIdentity.*` only |
| `src/VerifyIncremental.cpp`, `src/VerifyIncremental.hpp` | Do NOT edit in Android | Modified (Wave 1/2A) | **GUARDED** | No Android lane edits |
| `src/ConstEval.cpp` | Do NOT edit in Android | Modified (Wave 2A) | **GUARDED** | No Android lane edits |
| `src/cli/BenchRunner.cpp` | Do NOT edit in Android | Modified (Wave 1) | **GUARDED** | `@qa-reviewer` owns standalone `tools/android/bench-comparator/*` |
| `src/cli/TestBundle.cpp`, `src/cli/TestCommand.*`, `src/cli/TestInputs.*`, `src/cli/UnitTestRunner.*` | Do NOT edit in Android | Modified (Wave 1) | **GUARDED** | `@a5-gradle-cli` puts Android test runner in `tools/android/device-runner/*` & `src/cli/AndroidCommand.*` |
| `tests/test_benchmark_compare.py` | Do NOT edit in Android | Modified (Wave 1) | **GUARDED** | `@qa-reviewer` puts comparator self-tests in `tools/android/bench-comparator/*` & `tests/android/qa_*` |

## Cross-Lane Android Shared Boundaries (Internal to `feat-android-platform`)

| Path / Interface | Sole Writer / Owner | Consumers | Contract / Boundary |
| --- | --- | --- | --- |
| `cmake/CompilerTargets.cmake` | `@a1-targets` | `@a3-native-lib`, `@a5-gradle-cli`, `@a7-veyl` | Other lanes request new `.cpp` registration via `@a1-targets` |
| `docs/architecture/compiler-sources.csv` | `@a1-targets` | `@a3-native-lib`, `@a5-gradle-cli`, `@a7-veyl` | Single writer to prevent merge churn |
| `src/cli/Main.cpp` | `@a5-gradle-cli` (coordinated with `@a1-targets`) | `@a5-gradle-cli` | Dispatch `agni android ...` subcommand cleanly |
| `src/target/AndroidTarget.*`, `src/driver/link/AndroidNdkResolver.*` | `@a1-targets` | `@a2-runtime`, `@a3-native-lib`, `@a5-gradle-cli` | Shared `AndroidProvider`, typed reason families, API-qualified target triple |
| `tools/android/bindgen/*`, `runtime/jni/*` | `@a4-jni-kotlin` | `@a5-gradle-cli`, `@a7-veyl` | Deterministic binding descriptor -> Kotlin facade, C JNI adapter, version script, keep rules |
| `packages/rhift/*` (Android Vulkan surface/frame API) | `@a6-rhift` | `@a7-veyl` | Generation-tagged `ANativeWindow` + synchronous `surfaceDestroyed` detach barrier + Choreographer pacing |
| `packages/android-services/*` (P0/P1 contracts) | `@a8-services` | `@a7-veyl` | Versioned wire contract, stable error enum, fake + real Kotlin adapter |
| `src/driver/LinkPublication.cpp`, `src/driver/ArtifactValidation.cpp` | `@a3-native-lib` (coordinator approved #34) | `@a3-native-lib` | Minimal `m_Os == "android"` ELF/sidecar validation hooks; confirmed absent from `fix-native-audit-remediation` |
| `evidence/android/Agni-Android-Acceptance-Ledger.csv` | `@env-controls` | All lanes via `@qa-reviewer` | Sole writer; status updates only on verified artifacts |
| `evidence/android/toolchain-lock.json` | `@env-controls` | All lanes | Pinned JDK, SDK, NDK r30, cmdline-tools, bundletool paths & digests |

## Layer & Style Constraints Verified

- `scripts/compiler_layers.toml`:
  - `target` may include ONLY `abi base support protocol` (no filesystem/platform/LLVM).
  - `driver/link` may include ONLY `diagnostics model partition platform source target`.
  - `link` may include ONLY `base/concurrency cache/products platform support base`.
  - `runtime` may include nothing from host compiler layers.
  - `integrations/veyl` may include `driver/exports source base diagnostics lsp model package protocol support platform target modules syntax`.
- `STYLE_GUIDE.md` v1.1: C++23, `-fno-exceptions -fno-rtti`, `-Wall -Wextra -Wconversion -Wshadow -Wswitch-enum -Werror`, west-const, `std::expected`, PascalCase/Allman.
- `AGENTS.md` / `GEMINI.md`: paired lowercase hyphenated branch name `feat-android-platform` on both repos; no assistant prefixes.
