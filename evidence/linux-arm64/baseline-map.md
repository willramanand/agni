# Linux ARM64 Baseline Map (`1855a118e` -> `aca8811dc`)

Requirement: `XC-001` (P00 Reference baseline reconciliation).

## Revision Pin

- Design reference baseline commit: `1855a118ea0920a31ae4443d068a72903f81faaf` (`CMakeLists.txt`: `Agni VERSION 0.19.0`, `2026-12-30T01:53:42Z`).
- Actual branch baseline commit: `aca8811dc878452d9ba5e6dc682c2938dfe6ff26` (`CMakeLists.txt`: `Agni VERSION 0.19.2`, `2026-12-30T10:28:57Z`).
- Diff summary (`git diff --stat 1855a118e..aca8811dc`): 128 files changed, 7,976 insertions, 2,731 deletions across 6 commits.
- Prebuilt Windows host binary used for P00 captures: `runtime_build_optimizations/build/agni.exe` (`Debug`, `AGNI_DEV_MINIMAL_RUNTIME=OFF`, embedded version string `agni 0.19.0` from before the `0.19.2` CMake bump).

## Commits Between `1855a118e` and `aca8811dc`

| Commit | Date | Subject |
| --- | --- | --- |
| `5b8a5d2e4` | 2026-12-30 00:16:16 -0500 | `perf(compiler,runtime,cmake): add verified IR attributes, tagged-union overlap, TLS alloc counters, async frame compaction, and host PCH` |
| `afe925133` | 2026-12-30 01:40:31 -0500 | `fix(ir,perf-gate): preserve enum variant payloads in ShapeOf, update aggregate IR test and Linux link_input_bytes` |
| `1feeec62d` | 2026-12-30 09:33:43 +0000 | `chore(release): advance Agni after afe92513381793099ea8a8465b6118913f3438a0` |
| `585ebdfbd` | 2026-12-30 03:21:46 -0500 | `fix(stdlib): remediate stdlib audit findings across core, io, sync, task, os, crypto, http, data, and sql` |
| `ccc63c307` | 2026-12-30 04:20:41 -0500 | `fix(stdlib,docs): add posix doc comments, fix awslc binding order, and mark manual erased::boxed example @task::local` |
| `aca8811dc` | 2026-12-30 10:28:57 +0000 | `chore(release): advance Agni after ccc63c30730e5f84e7ead2b71208ad984a35706c` |

## Impacted Cross-Compilation Areas Changed Since `1855a118e`

- `CMakeLists.txt`: bumped `0.19.0` -> `0.19.2`; added `AGNI_ENABLE_PCH` and `AGNI_DEV_MINIMAL_RUNTIME` options.
- `cmake/CompilerTargets.cmake`: added opt-in PCH target configuration (`AGNI_ENABLE_PCH`).
- `cmake/Runtime.cmake`: added `AGNI_DEV_MINIMAL_RUNTIME` fast-dev skip for trace/non-O0/O2 runtime variants.
- `runtime/panic.c`: TLS-sharded allocator/deallocator counters with FLS/pthread exit flush (867 diff lines; must be audited for AArch64 Linux pthread TLS exit handling in L2).
- `src/driver/BuildIdentity.cpp`, `src/driver/EmitBatch.cpp`, `src/driver/ObjectBuild.cpp`: touched by `5b8a5d2e4` (verify no drift when L5/L8 rebase).
- `stdlib/std/sys/posix.agni`, `stdlib/std/fs/root.agni`, `stdlib/std/task/reactor.agni`: updated in `585ebdfbd` and `ccc63c307` (must be audited against real AArch64 Linux headers in L7).
- `tests/test_compiler.py`: aggregate IR regex updates in `afe925133`; `test_cross_object_emission` unchanged since `1855a118e`.
- `docs/manual/26-async.md`: marked recursive boxed example `@task::local` in `ccc63c307`.

## Baseline Symbol & Assumption Map (`aca8811dc`)

| Symbol / Assumption | File:Line | Current Behavior & Lane |
| --- | --- | --- |
| `NativeTargetAvailable(const TargetDescription&)` | `src/Target.hpp:31`, `src/Target.cpp:266` | Conflates host target, object emission, link support, and execution (split in L1). |
| `NativeTargetAvailable` callers | `src/Target.cpp:564`, `src/Noop.cpp:1113`, `src/cli/ProjectCommand.cpp:142`, `src/driver/FilePlan.cpp:141`, `src/driver/Information.cpp:46,48` | Gate linked build (`E0901`), no-op eligibility, and `capabilities` (`host_only` vs `codegen_only`). |
| `E0901` cross-link refusal | `src/driver/FilePlan.cpp:143` | Emits `"native build backend for target '<target>' is unavailable; use check for cross-target analysis or build --emit-obj for its objects"`. |
| `AGNI_RUNTIME_TRIPLE` bootstrap | `scripts/link_command.cmake:7,9,20,39,57,130,231` | Sets only `x86_64-pc-windows-msvc` or `x86_64-unknown-linux-gnu`; no `aarch64` branch (L2). |
| `AGNI_RUNTIME_TRIPLE` consumers | `cmake/Runtime.cmake:8,69,100,147,167,188`, `scripts/compiler_identity.cmake:32`, `scripts/embed_runtime.cmake:14`, `src/RuntimeEmbed.cpp:10,28-29,46-47,61-62` | Embedded single-triple runtime assumption (parameterized in L2). |
| Hardcoded `x86_64-unknown-linux-gnu` link driver | `src/link/LinkPlan.cpp:420` | Hardcoded portable Linux triple fallback (fix in L4). |
| Hardcoded `x86_64-unknown-linux-gnu` tool lookups | `src/NativeTools.hpp:238,285`, `src/ffi/bind_c/ClangFallback.hpp:1139` | x86-64 resource/profile assumptions (fix in L2/L6). |
| `test_cross_object_emission` | `tests/test_compiler.py:25062-25130` | Bundles 6-profile object emission, host identity, `--progress`, `run --emit-obj`, and `E0901` check (split in L10). |
| `capabilities` schema 2.0 | `src/driver/Information.cpp:46-48` | Reports `code_generation: host_only|codegen_only`, `native_execution: available_requires_host_C_toolchain|unavailable`. |

## Repository Rules Verified

- Branch naming: `AGENTS.md` / `GEMINI.md` require lowercase hyphenated purpose-based names (`feat-linux-arm64-toolchains`), no assistant prefixes.
- C++ standard & constraints: C++23, no exceptions, no RTTI, `std::expected`, formatting via `.clang-format` / `.clang-tidy`, conventions in `STYLE_GUIDE.md`.
- Layer boundaries: `scripts/compiler_layers.toml` restricts `target` to `abi base support protocol` (no fs/platform/LLVM) and `driver/link` to `diagnostics model partition platform source target`.
- Docs validation: `scripts/check_doc_links.py` enforces relative links, backticked `docs/...` paths, bare `*.md` references, and status headers on `docs/architecture/*.md`.
- Note on stale doc reference: `docs/architecture/manual-limitations.md` references `test_cross_object_emission` and `test_embedded_runtime` in `tests/test_compiler.py`; L10 keeps `test_cross_object_emission` intact while splitting secondary checks into dedicated methods.
