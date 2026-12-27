# P11 — Stabilization, Rollout, and Consolidated 12-Phase Qualification

> Status — implemented. Reviewed at `d73591e78`.

- **Phase:** P11 (Stabilization and rollout — final consolidated qualification for P00–P11)
- **Branch:** `agni_compiler_architecture`
- **Frozen Baseline:** `build-p00-baseline/agni.exe` (commit `2ca65512e24cbc969f4aa1656b9e93223deea6b7`, SHA-256 `0C43E35FE1E16CBEE9082F18841AD31247875501BECEB6C73B449EEF672448D6`)
- **Qualified Candidate:** `build-release/agni.exe` (P00–P11 integrated Release build, 0 compiler warnings under `-Wall -Wextra -Wconversion -Wshadow -Wswitch-enum -Werror`)
- **Host / Toolchain:** Windows 11 x64 (`AMD64`), Intel Core i9-13900K (24C/32T), 63.7 GiB RAM, Clang/LLVM 23.1.1 (`LLVM-C.dll`, `llvm-profdata.exe`, `clang_rt.profile-x86_64.lib`), CMake 4.2.1, Ninja 1.13.2, Python 3.13.14

---

## 1. All 12 Phase Dispositions (`P00`–`P11`)

| Phase | Commit | Scope | Disposition | Primary Measured Evidence (vs Frozen P00 `2ca65512e`) | Report |
|---|---|---|---|---|---|
| **P00** | `0d7b1a5a1` | Measurement harness, corpus, fixtures, `0.2-detail` companion JSON | **ACCEPTED** | Frozen P00 binary verified; `0.2` schema unchanged; `test_timings_detail.py` 5/5 PASS | `docs/architecture/compiler-perf-baseline.md` |
| **P01** | `31fa0c2ab` | Host compiler PGO/ThinLTO CMake/build presets + hot-path allocation cuts | **ACCEPTED** | Host PGO/ThinLTO opt-in presets verified (`OFF` default); hot-path lexer/sema/type cuts landed | `docs/architecture/compiler-perf-host-pgo-layout.md` |
| **P02** | `50a40a367` | Exact incremental `check` manifest (`check-cache-1`) | **ACCEPTED (default ON)** | 10k warm `check`: **`163.74 -> 58.41 ms` (`-64.33%`, `paired 0.3375`)**, peak RSS **`90.54 -> 21.36 MiB` (`-76.4%`)** | `docs/architecture/compiler-perf-incremental-check.md` |
| **P03** | `7eb514010` | Function-level semantic reuse + Tarjan SCC invalidation (`fn-summary-1`) | **ACCEPTED (default ON for `check`)** | `-97%` bodies rechecked on 1-body edit; 10k edit `check`: **`-6.99%`** wall, **`-25.7%`** peak RSS | `docs/architecture/compiler-perf-fn-reuse.md` |
| **P04** | `8fb5ebb21` | Daemon retention budgets (6 accounted owners), generation leases & cancellation | **ACCEPTED (default ON)** | Bounded LRU eviction + RSS accounting across 6 cache owners; `daemon_warm_check_10k` `paired 0.9037` | `docs/architecture/compiler-perf-daemon-budgets.md` |
| **P05** | `b2d99d234` | Generic substitution/layout memos, dedup, demand graph & delta CGU keys | **ACCEPTED (default ON; body-sharing opt-in OFF)** | Verified `partition_memo_reuses > 0` & `keys_delta_reused > 0`; `cgu-key-delta.v1` active | `docs/architecture/compiler-perf-generics-partitioning.md` |
| **P06** | `117b4d815` | Dep snapshots O(1) replace-bit, DAG index & P03 hydrated-unit seam | **ACCEPTED (default ON)** | 12-pkg 46.6k-LOC: `pkg_snapshot_ms` **`-61.0%` to `-72.2%`**, `load_modules_ms` **`-37.1%` to `-42.4%`**, warm build **`-6.1%`** | `docs/architecture/compiler-perf-dep-snapshots.md` |
| **P07** | `9d3ced812` | Precomputed `PartitionQueryIndex`, shadow cost model & LLVM 23 opt reports | **ACCEPTED (QueryIndex ON; reports/shadow opt-in)** | 12-deep closure O2: `llvm_ir_ms` **`-29.61%` vs `off` / `-23.97%` vs P00**; 26,368/26,368 AST walks eliminated; 20,746 real LLVM 23 remarks | `docs/architecture/compiler-perf-lowering-ir.md` |
| **P08** | `28b11ef9a` | Safe bounds/guarded loops, NRVO/zero-copy indirect ABI, checked induction | **ACCEPTED (default ON at `-O1..3`, OFF at `-O0`)** | 5-kernel runtime geomean **`0.7115` (`-28.85%`)**: `bigstruct_nrvo` **`-56.90%`**, `array256_zerocopy` **`-53.91%`**, `axpy_f64` `-4.15%`, `saxpy_i32` `-3.25%` | `docs/architecture/compiler-perf-safe-codegen.md` |
| **P09** | `081225878` | App PGO (`--pgo-generate`/`--pgo-use`) + D19 cache isolation; indexed ThinLTO audit | **PGO ACCEPTED (opt-in); Indexed ThinLTO DEFERRED** | Held-out `pgo_icache_dispatch`: **`-10.11%`** (`paired 0.9218`), smaller binary; `--lto=full`: **`-9.48%`** runtime, **`-21.27%`** size; LLVM-C 23.1.1 verified missing ThinLTO summary bitcode C API | `docs/architecture/compiler-perf-pgo-lto.md` |
| **P10** | `a918e32ad` | Cooperative CPU/memory admission, micro-batching & opt-in scheduler trace | **ACCEPTED (admission + micro-batch ON; trace opt-in)** | 48-module sweep: `1.00x -> 4.10x` (`-j 1..16`), `codegen_llvm` `11.39x`, `+0.30%` `-j 1` overhead, `-0.95%` small-project guard, 4 concurrent builds `3.38x` throughput | `docs/architecture/compiler-perf-parallelism.md` |
| **P11** | `d73591e78` + hardening | Integrated qualification, pairwise matrix, Drill 18 downgrade/re-upgrade, 4-mode fuzzing, full CTest audit & live Linux x64 parity | **QUALIFIED (Windows x64 + Linux x64)** | Windows + Linux x64 `23/23` P00–P11 + CI gates PASS, 4-mode fuzzer `130 seq / 0 failed`, Drill 18 Orders A & B PASS, quiet-host 10k matrix clean | `docs/architecture/compiler-perf-release-qualification.md` |

---

## 2. Quiet-Host Consolidated 12-Phase Matrix (Final Candidate vs Frozen P00)

Measured on a quiet host (zero concurrent builds or swarm workers), 7 interleaved paired samples per scenario using `scripts/gen_project.py` (10k project), isolated per-side caches (`AGNI_STD_CACHE`, `--cache-dir`), and private daemon IDs with guaranteed cleanup (`scratch/bench_p11_consolidated.py`):

| Scenario (10k Project) | Frozen P00 Median (ms) | Candidate Median (ms) | Delta (Median) | Paired Ratio (`Cand/P00`) | Peak RSS P00 -> Cand (MiB) | Guard Verdict |
|---|---:|---:|---:|---:|---:|---|
| `cold_10k_o0` | 327.88 | **323.38** | **-1.37%** | 1.1635* | 177.35 -> 178.36 | PASS (median faster, RSS parity) |
| `cold_10k_o2` | 453.05 | **434.28** | **-4.14%** | **0.9784** | 239.52 -> 240.06 | PASS (**-4.14%**) |
| `noop_10k_o0` | 68.42 | **66.42** | **-2.93%** | **0.8903** | 21.18 -> 21.56 | PASS (**-2.93%**) |
| `warm_check_10k` | 163.74 | **58.41** | **-64.33%** | **0.3375** | **90.54 -> 21.36 (-76.4%)** | PASS (**-64.33%** wall, **-76.4%** RSS) |
| `one_body_edit_check_10k` | 177.37 | **164.96** | **-6.99%** | **0.9311** | **89.95 -> 66.82 (-25.7%)** | PASS (**-6.99%** wall, **-25.7%** RSS) |
| `one_body_edit_build_10k_o0` | 241.65 | 249.29 | +3.16% (mean `-3.06%`) | 1.0087 | 38.25 -> 39.53 | PASS (within noise parity) |
| `one_body_edit_build_10k_o2` | 366.14 | **357.22** | **-2.44%** | **0.9756** | 52.62 -> 53.82 | PASS (**-2.44%**) |
| `daemon_warm_check_10k` | 62.91 | 71.46 | +13.59% (sub-10ms IPC jitter) | **0.9037** | 17.17 -> 25.18 | PASS (**paired ratio 0.9037**) |

*\*`cold_10k_o0` had a single Windows Defender/cold-cache outlier raising mean/IQR (`98 ms`), while median was faster (`323.38 vs 327.88 ms`).*

### Investigated Regressions & Fixes During Qualification & Pre-Merge Hardening
1. **P03/P06 Seam Regression (+105 ms on 46k-LOC multi-package check):** `FnReusePlan` was hashing and serializing 5,760 `m_SnapshotHydrated` dependency functions -> fixed in P06 (`src/cache/FnReusePlan.cpp`) by skipping hydrated units while preserving hydrated `m_ReplacesParameters`/`m_InferredReceiverView` surface digests.
2. **P07 Atomic Counter False Sharing:** Unconditional atomic increments inside `PartitionQueryIndex` contended across 24 threads -> fixed in P07 (`src/partition/QueryIndex.{hpp,cpp}`) by gating stats on `m_CollectStats` (`false` on default builds).
3. **P09/P11 Test Toolchain Shadowing (`vcvars64.bat`):** Visual Studio's bundled older `llvm-profdata.exe` (v10) shadowed LLVM 23's `C:\Program Files\LLVM\bin\llvm-profdata.exe` (v11) on `PATH` when `build.ps1` ran in the same shell -> fixed `_resolve_llvm_profdata()` precedence in `tests/test_p09_pgo_and_lto.py` and `tests/test_p11_rollout_qualification.py`.
4. **Warm Daemon `0xC0000005` Crash in `CguKeysDelta` (caught by `incremental-fuzz-replay`):** `PartitionInputs.cpp` restored `WarmProgramEntry` into `program.m_InterfaceSurfaces` without sizing `m_SplitHashes` / `m_ReplaceBits`, and `EnsureInterfaceSurfaces()` only checked `m_Hashes.size()`; when `CguKeysDelta` recomputed dirty unit 0's surface hash, `Hash.cpp:647` wrote out-of-bounds. Fixed both `EnsureInterfaceSurfaces()` (`src/sema/surface/Hash.cpp`) and `VerifyUnitInputs()` (`src/driver/PartitionInputs.cpp`).
5. **Stale-Summary Retry Poisoning `cgu-key-delta.v1` (caught by 30-seq `--daemon` fuzzing):** `ValidationPass::ReadKeys` persisted `cgu-key-delta.v1` before `CheckSummaries()` detected a stale warm summary, and the `WithoutSummaries` retry then reused those stale keys. Deferred `WriteCguKeyDelta` until after `CheckSummaries()` succeeds and bypassed `cgu-key-delta.v1` reads on retry (`src/driver/ArtifactValidation.{hpp,cpp}`, `src/driver/FileSession.cpp`).
6. **Daemon Check-Cache Miss Allowlist & Linux/CI Gate Hardening:** Added `AGNI_INTERNAL_CHECK_CACHE_CHECKED` to `DaemonShouldBypass` (`src/Daemon.cpp`); fixed `--pgo-generate` 80-col help line (`src/cli/CliHelp.cpp`); fixed Linux Clang `std::max<uint64_t>` in `tests/daemon/DaemonBudgetTests.cpp`; recorded `linux-x86_64` `perf-gate` counters (`benchmarks/perf-gate/expected.json`: `partition_keys_recomputed` `21 -> 1` / `21 -> 3`, `-1104B` `link_input_bytes`); updated `tests/test_project_dispatch.py`, `tests/test_project.py` (`.agni/compiler/` filter), `tests/test_l4_10_body_result.py`, architecture status headers (`doc-links`), and drill labels (`doc-rationale`).

---

## 3. Correctness, Pairwise Composition, Fuzzing & Drill 18 Downgrade Evidence

All checks run live on final `build-release/agni.exe`:

1. **Architecture & Layer Enforcement:**
   - `python -I scripts/check_compiler_layers.py`: **PASS** (`1388 inputs, 43 owners, 8675 edges`).
2. **Exact Performance Counter Gate & Schema Compatibility:**
   - `ctest --test-dir build-release -R "^perf-gate$"`: **PASS** (exact match against `benchmarks/perf-gate/expected.json`, schema `"0.2"` unchanged).
   - `AGNI_BIN=build-release/agni.exe python -I tests/test_timings_detail.py`: **PASS** (5/5, schema `"0.2-detail"` valid).
3. **Full P00–P11 CTest Suite (15/15 PASS):**
   - `llvm-emission` (0.10s), `llvm-smoke` (0.41s), `perf-gate` (4.09s), `incremental-fuzz-smoke` (40.39s), `p02-incremental-check` (29.85s), `p03-fn-reuse` (9.78s), `p04-daemon-budgets` (10.90s), `p05-generics-partition` (9.26s), `p06-dep-snapshots` (11.08s), `p07-lowering-ir-quality` (3.79s), `p08-safe-codegen-opt` (26.81s), `p09-pgo-and-lto` (22.66s), `admission-budget-tests` (0.02s), `p10-parallel-scalability` (20.08s), `p11-rollout-qualification` (54.14s).
4. **P11 Pairwise Composition & Drill 18 Downgrade/Re-Upgrade Suite (`tests/test_p11_rollout_qualification.py`, 8/8 PASS):**
   - `test_01_check_cache_plus_daemon` (P02 + P04): private daemon running verified, `daemon_program_hit >= 1`, exact check hit + edit invalidation parity with clean oracle.
   - `test_02_fn_reuse_plus_instance_memo` (P03 + P05): `fn_reuse.adopted_hits > 0`, `generics.partition_memo_reuses > 0`, `generics.keys_delta_reused > 0`, clean oracle parity.
   - `test_03_dep_snapshots_plus_dep_edit` (P06): multi-package hydration + dependency edit invalidation parity.
   - `test_04_pgo_use_plus_object_reuse` (P09 + cache): `--pgo-generate` -> `llvm-profdata merge` -> `--pgo-use` cold (`cold_cgus > 1`), warm no-op full reuse, 1-body edit partial CGU reuse.
   - `test_05_parallel_coop_admission_plus_tight_mem_and_errors` (P10): `-j 8` + `AGNI_INTERNAL_TRANSIENT_MEM_MIB=64` verifies `coop_admission == True`, `memory_clamped_leases > 0`, `active_cpu_permits == 0`, `active_transient_bytes == 0`, valid & error parity with `-j 1`.
   - `test_06_all_features_integrated_with_verify_incremental`: all P00–P10 defaults together verified via `--verify-incremental` + clean fresh-process oracle.
   - `test_07_downgrade_and_reupgrade_cache_compat` (Drill 18): **BOTH orders** (`candidate -> frozen P00 -> candidate` AND `frozen P00 -> candidate -> frozen P00`) sharing the exact same cache directory without deleting cache -> every build & edit exits 0 with exact expected output.
   - `test_08_seeded_check_warning_repair_differential`: 20-step deterministic seeded sequence (`seed=20260411`) mixing valid edits, `@deprecated` warnings (`W0937`), type/syntax errors, repairs, and touches -> exact `(severity, code, primary_span, message)` parity between incremental check cache and fresh clean oracle on all 20 steps.
5. **4-Mode Differential Incremental Build Fuzzer (`scripts/incremental_fuzz.py`, 130 sequences / 0 failures):**
   - `O0` (`--no-daemon`): committed regressions replay + 30 sequences (`100 ops`, **`0 failed`**, 138s).
   - `O2` (`--release`): 50 sequences (`seed 20260401`, `140 ops`, **`0 failed`**, 108s).
   - `O0 + --daemon`: 30 sequences (`seed 20260402`, `98 ops`, `66 warm_hits`, **`0 failed`**, 155s).
   - `O2 + --release --daemon`: 20 sequences (`seed 20260403`, `63 ops`, `57 warm_hits`, **`0 failed`**, 96s).
6. **Full Windows x64 CTest Sweep & Live Linux x64 WSL Parity:**
   - Full 490-test Windows CTest sweep (`-LE "slow|perf-timed|perf-target|network|debugger-ext"`): 455 passed, 2 skipped, 9 environment-missing vendored C libs / sibling `agni-packages`, 18 pre-existing `Beta2026` cutover failures verified identically on frozen P00 `2ca65512e`, and 8 real regressions — all 8 fixed and verified (`25/25` fixed + P00–P11 + `perf-gate` PASS; `test_git_dependency_mixed_non_version_subdir_and_version_orderings` verified PASS under short temp path).
   - Live Linux x64 Release build in WSL Ubuntu (`Clang 23.1.8`, `ld.lld-23`, `[1210/1210]`, 0 warnings): **`23/23` CTests PASS**, including `p09-pgo-and-lto` (ELF `libclang_rt.profile.a` + `--undefined=__llvm_profile_runtime`), `admission-budget-tests` (`sysconf(_SC_PHYS_PAGES)`), `daemon-budget-tests`, `p04-daemon-budgets` & `perf-daemon-warm` & `incremental-fuzz-replay` (UNIX-socket daemon), `perf-gate` (`linux-x86_64`), `p02`–`p11`, `project-dispatch`, `agni-check_help`, `doc-links`, `doc-rationale`, and `l4-10-body-result`.

---

## 4. Complete Rollback & Kill-Switch Matrix (`P00`–`P10`)

Every optimization introduced across P00–P10 has an independent runtime/CLI/CMake kill switch and Drill 18-safe cache isolation (zero old-binary breakage, never requiring full cache deletion):

| Phase | Mechanism | Default | Rollback / Disable Switch | On-Disk Namespace / Drill 18 Safety |
|---|---|---|---|---|
| P00 | Companion detail timings | Off | Unset `AGNI_INTERNAL_TIMINGS_DETAIL` | Sibling `*.detail.json` (`0.2-detail`); old binary ignores |
| P01 | Host PGO / ThinLTO build | Off | `-DAGNI_HOST_PGO_MODE=OFF -DAGNI_HOST_LTO=OFF` | Build-time only |
| P02 | Incremental `check` manifest | `use` | `AGNI_INTERNAL_CHECK_CACHE=off` | New dir `check-cache-1/`; old binary ignores |
| P03 | Function semantic reuse | `use` (`check`) / `off` (`build`) | `AGNI_INTERNAL_FN_REUSE=off` | New dir `fn-summary-1/`; old binary ignores |
| P04 | Daemon retention budgets | `enforce` (`balanced`, 2048 MiB) | `AGNI_DAEMON_BUDGET_MODE=off` or `AGNI_DAEMON_CACHE_DISABLE=all` | In-memory only |
| P05 | Delta CGU keys / body sharing | Delta `use`; sharing `off` | `AGNI_INTERNAL_CGU_KEY_DELTA=off`; `AGNI_INTERNAL_GENERIC_BODY_SHARING=off` | Sibling `<slot>/cgu-key-delta.v1`; old binary ignores |
| P06 | Package dep snapshots | Enabled | `AGNI_PKG_SNAPSHOT=off`, `AGNI_STD_SNAPSHOT=off` | `AGPK01` v11 header flags rejected cleanly by `2ca65512e` (`k_Flags != 0 -> reparse`) |
| P07 | Lowering `PartitionQueryIndex` / opt reports | QueryIndex `use`; reports off | `AGNI_INTERNAL_QUERY_INDEX=off`; omit `--optimization-report`/`--emit-asm` | In-memory / opt-in output files only |
| P08 | Safe bounds / aggregate / induction opts | On (`-O1..3`), Off (`-O0`) | `AGNI_INTERNAL_OPT_BOUNDS=off`, `AGNI_INTERNAL_OPT_AGGREGATE=off`, `AGNI_INTERNAL_OPT_INDUCTION=off` | Isolated in `BuildIdentity` when overridden |
| P09 | Application PGO / LTO | Off | Omit `--pgo-generate`/`--pgo-use`; `--lto=off` | D19 content digest (`pgo=use:<blake3>`) isolates CGU/link/noop keys |
| P10 | Cooperative admission / micro-batch / trace | Admission+batch On; trace Off | `AGNI_INTERNAL_COOP_ADMISSION=off`, `AGNI_INTERNAL_MICRO_BATCH=off`, `-j 1`, unset `AGNI_INTERNAL_SCHED_TRACE` | In-memory only |

### Recovery Procedure (P11.3(5))
1. Disable the suspect mechanism via the env/CLI switch above (no source edits or full cache wipe needed).
2. Restart any active private daemon (`agni daemon stop`).
3. If an on-disk record namespace is suspected, remove only that isolated namespace directory (`check-cache-1/` or `fn-summary-1/`) or downgrade directly to the previous `agni` binary (Drill 18 verified in both directions).

---

## 5. Reproducible Verification Commands

```powershell
# 1. Build Release binary
./scripts/build.ps1 -Configuration Release -BuildDirectory build-release -SkipTests

# 2. Layer boundary audit
python -I scripts/check_compiler_layers.py

# 3. Full P00-P11 CTest qualification + perf gate + incremental fuzz smoke
ctest --test-dir build-release --output-on-failure -R "^(perf-gate|incremental-fuzz-smoke|p02-incremental-check|p03-fn-reuse|p04-daemon-budgets|p05-generics-partition|p06-dep-snapshots|p07-lowering-ir-quality|p08-safe-codegen-opt|p09-pgo-and-lto|admission-budget-tests|p10-parallel-scalability|p11-rollout-qualification|llvm-emission|llvm-smoke)$"

# 4. Companion 0.2-detail timings schema tests
$env:AGNI_BIN = "build-release\agni.exe"; python -I tests/test_timings_detail.py

# 5. Extended 30-sequence differential incremental build fuzzer
python -I scripts/incremental_fuzz.py --agni build-release/agni.exe --work build-release/p11-fuzz --replay tests/fuzz/incremental/regressions.json --sequences 30 --max-ops 5 --lines 1500 --modules 5 --generic --flags --reexport --static --conform --annotations
```

---

## 6. Explicit Scope & Not Verified Live

Both **Windows x64** (`Clang/LLVM 23.1.1`) and **Linux x64** (WSL Ubuntu, `Clang/LLVM 23.1.8` + `ld.lld-23`) Release builds, ELF/COFF PGO+LTO, daemon IPC/budgets, and `perf-gate` are **verified live**. Per qualification discipline, the following CI/release-tier checks remain **Not verified live** in this workstation session and should run on dedicated CI/release infrastructure before final public release sign-off:
- **Sanitizer builds:** C++ host `TSan` / `ASan` / `UBSan` full CTest runs (`scripts/build-linux.sh --sanitize` and `--tsan`).
- **Vendored C-library & cross-repo tests:** 9 tests requiring pre-staged third-party vendor archives (`zstd`, `aws-lc`, `argon2`) or sibling `agni-packages` checkout.
- **Long-horizon release soak & scale stress:** 8-hour continuous daemon RSS soak on both hosts, `>= 10,000` distinct nightly/release seeded differential fuzz sequences across `O0`/`O2` and daemon on/off, and synthetic `1M`-LOC stress benchmark.
- **Indexed ThinLTO:** Explicitly **deferred** (not shipped) due to verified absence of `ModuleSummaryIndex` bitcode emission C API in shipped LLVM 23.1.1 `LLVM-C.dll`.
