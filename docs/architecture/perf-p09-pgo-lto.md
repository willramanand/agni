# P09 — Application Profile-Guided Optimization and LTO

> Status — implemented. Reviewed at `081225878`.

- **Phase:** P09 (Application profiles and LTO)
- **Disposition:**
  - **P09.1 Application PGO (`--pgo-generate=<dir>` / `--pgo-use=<file>`):** **ACCEPTED (opt-in, default off)**
  - **P09.2 Indexed ThinLTO:** **DEFERRED (verified negative LLVM-C 23.1.1 capability evidence)**; explicit `--lto=full` retained and benchmarked against `O2/O3 --lto=off`; `--lto=thin` retained as warned full-LTO alias
- **Baseline:** Frozen `build-p00-baseline/agni.exe` (`2ca65512e`, SHA-256 `0C43E35FE1E16CBEE9082F18841AD31247875501BECEB6C73B449EEF672448D6`)
- **Host / Toolchain:** Windows 11 x64 (`AMD64`), i9-13900K (24C/32T), 63.7 GiB RAM, Clang/LLVM 23.1.1 (`LLVM-C.dll`, `llvm-profdata.exe`, `clang_rt.profile-x86_64.lib`)

## 1. Changes Delivered

1. **LLVM Backend PGO Pipeline (`src/backend/llvm/Emit.{hpp,cpp}`):**
   - Added `PgoMode` (`Off`, `Generate`, `Use`) and `EmitOptions::{m_PgoMode, m_PgoPath}`.
   - `PgoMode::Generate`: injects hidden COMDAT `linkonce_odr` `__llvm_profile_filename` pinned in `llvm.used` (`<dir>/default_%m_%p.profraw`, safe for concurrent training processes without overwriting each other) and prepends `pgo-instr-gen,instrprof,` before `default<Ox>`.
   - `PgoMode::Use`: sets `-pgo-test-profile-file=<path>` under `g_PgoProfileMutex`, prepends `pgo-instr-use,`, and surfaces `LLVMDSError` diagnostics cleanly through `LlvmDiagnosticGuard` so corrupt/mismatched `.profdata` fails with explicit `E9001` instead of silently ignoring the profile.
2. **Profile Runtime Discovery & Linking (`src/NativeTools.hpp`, `src/link/LinkOptions.{hpp,cpp}`, `src/driver/NativeCommand.cpp`):**
   - Added `NativeTools::ProfileRuntime()` (`AGNI_PROFILE_RUNTIME` override + LLVM resource-dir search for `clang_rt.profile-x86_64.lib` / `libclang_rt.profile.a`) and `NativeTools::ProfData()`.
   - Added `ProfileRuntimeLinkArguments(os)` (including `--undefined=__llvm_profile_runtime` and `--icf=none` on Linux when `--icf=safe` is present) linked once in `NativeCommand.cpp` when `m_PgoMode == PgoMode::Generate`.
3. **Driver Validation, D19 Cache Isolation, Daemon Bypass & Provenance (`src/driver/{FileRequest.{hpp,cpp},FilePlan.{hpp,cpp},BuildIdentity.cpp,EmitUnit.cpp,EmitBatch.cpp}`, `src/Daemon.cpp`):**
   - Strict `E0005` rejection for mutual exclusion (`--pgo-generate` + `--pgo-use`), missing/empty/corrupt `.profdata`, `--opt-level=0`, `--lto=full|thin`, sanitizers, and `--emit-obj`.
   - D19 content-digest cache key (`m_PgoKey`): `--pgo-use` hashes the exact `.profdata` file bytes via BLAKE3 (`pgo-use:<hex>`) into CGU, link, and no-op cache identities so replacing a `.profdata` file at the same path always invalidates stale objects.
   - Bypasses the persistent daemon for `--pgo-generate` / `--pgo-use` (avoids process-global LLVM `cl::opt` `-pgo-test-profile-file` conflict across daemon requests).
   - Populates `OptReportPayload::m_ProfileProvenance` (`"pgo-use:<digest>"` / `"pgo-generate"`).
   - Forces LLVM backend (disables `fast_x64`) when `m_PgoMode != PgoMode::Off`.
4. **Project-Mode CLI Parity & Help (`src/cli/{ProjectOptions.{hpp,cpp},ProjectBuild.cpp,CliHelp.cpp}`):**
   - Wired `--pgo-generate=<dir>` and `--pgo-use=<file>` into `agni build` project mode with in-process no-op bypass and help documentation.
5. **E2E Regression Suite (`cmake/tests/Benchmarks.cmake`, `tests/test_p09_pgo_and_lto.py`):**
   - Added `p09-pgo-and-lto` CTest covering: concurrent training + `llvm-profdata merge` + `!prof` IR consumption + zero deploy `.profraw`, D19 same-path `.profdata` replacement flipping `dispatch` `!prof branch_weights` from `(99990, 10)` to `(10, 99990)`, strict `E0005` rejections, project-mode parity, and `--lto=off`/`full`/`thin` parity + alias warning.

## 2. Indexed ThinLTO Capability Audit (P09.2)

Inspected the shipped LLVM 23.1.1 C library via `llvm-readobj --coff-exports "C:\Program Files\LLVM\bin\LLVM-C.dll"`:
- Exported bitcode symbols are limited to `LLVMWriteBitcodeToFD`, `LLVMWriteBitcodeToFile`, `LLVMWriteBitcodeToFileHandle`, and `LLVMWriteBitcodeToMemoryBuffer`.
- **Zero** LLVM-C API exists to construct or emit a ThinLTO `ModuleSummaryIndex` alongside bitcode (required for indexed ThinLTO with `lld-link` / `ld.lld`).
- **Decision:** Leave indexed ThinLTO deferred with this verified negative evidence. Keep `--lto=full` as the explicit cross-module LTO workflow and `--lto=thin` as a warned full-LTO alias.

## 3. Correctness & Architecture Verification

- `python -I scripts/check_compiler_layers.py`: **PASS** (`1384 inputs, 43 owners, 8660 edges`).
- Release build (`./scripts/build.ps1 -Configuration Release -BuildDirectory build-release -SkipTests`): **0 warnings, 0 errors**.
- CTests (`build-release`):
  - `p09-pgo-and-lto` (5/5): **PASS** (21.36s)
  - `llvm-emission`: **PASS**
  - `llvm-smoke`: **PASS**
  - `perf-gate`: **PASS** (exact counter match, zero drift)
  - `p07-lowering-ir-quality`: **PASS**
  - `p08-safe-codegen-opt`: **PASS**
- `AGNI_BIN=build-release/agni.exe python -I tests/test_timings_detail.py`: **PASS** (5/5).

## 4. Live Performance Evidence

Measured on CPU 0 (`SetProcessAffinityMask`), 15 interleaved samples per workload, using separate training seeds (`train_alpha_1`, `train_beta_2`) and a **held-out** evaluation seed (`held_out_eval_seed_2026_z`). Output hashes matched byte-for-byte across P00, candidate PGO-off, and candidate PGO-use.

### 4.1 Application PGO (Held-Out Workloads)

| Workload | Frozen P00 `--release` (ms) | Cand `--release` off (ms) | Cand `--pgo-use` (ms) | Delta (`use` vs `off`) | Paired Ratio (`use/off`) | Binary Size (`off` -> `use`) | Build Time (`off` -> `use`) |
|---|---:|---:|---:|---:|---:|---:|---:|
| `pgo_icache_dispatch` (skewed 16-cold / 2-hot cascade) | 59.03 | 62.13 | **55.85** | **-10.11%** | **0.9218** | 218,624 -> 217,088 B (-0.70%) | 892.65 -> 905.91 ms |
| `pgo_interpreter` (multi-handler skewed dispatch) | 93.92 | 95.85 | 95.91 | +0.06% | **0.9856** | 229,376 -> 227,840 B (-0.67%) | 1,032.84 -> 963.65 ms |
| **2-Workload Paired Geomean** | — | — | — | — | **0.9532 (-4.68%)** | smaller on both | ~parity |

- Meets P09 exit criterion: **-10.11%** median (`-7.82%` paired) on the named skewed hot/cold dispatch workload on held-out input, smaller binary size, identical semantics, zero `.profraw` emissions from `--pgo-use` binaries.

### 4.2 LTO Matrix (16-Module Cross-Module Workload, Cold + Warm 1-File Edit + Held-Out Runtime)

| Variant | Cold Wall (ms) | Cold Link (ms) | Warm Wall (ms) | Warm Link (ms) | Warm CGUs Reused | Size (bytes) | Runtime Median (ms) | Runtime vs `O2 off` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Frozen P00 `O2 --lto=off` | 987.63 | 129.21 | 586.48 | 97.12 | 62 / 64 | 209,408 | 702.91 | — |
| Cand `O2 --lto=off` | 729.96 | 95.15 | 541.44 | 98.84 | 62 / 64 | 209,408 | 735.13 | 0.00% |
| Cand `O3 --lto=off` | 686.29 | 96.88 | 573.71 | 96.54 | 62 / 64 | 209,920 | 719.28 | -2.16% |
| Cand `O2 --lto=full` | 816.00 | 240.64 | 653.54 | 231.00 | 62 / 64 | **164,864 (-21.27%)** | **665.46** | **-9.48%** (`paired 0.9093`) |

## 5. Rollback & Capability Gates

- PGO is strictly opt-in (`--pgo-generate=<dir>` / `--pgo-use=<file>`); default builds never touch profile passes or `clang_rt.profile`.
- LTO defaults to `--lto=off`; `--lto=full` is explicit opt-in; `--lto=thin` emits an explicit compatibility warning and aliases `--lto=full`.
- **Not verified live:** Linux ELF `libclang_rt.profile.a` + `--undefined=__llvm_profile_runtime` link path (implemented per contract, host is Windows x64).
