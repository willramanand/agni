# P10 — Parallelism and Scalability

> Status — implemented. Reviewed at `a918e32ad`.

- **Phase:** P10 (Parallelism and scalability)
- **Disposition:** **ACCEPTED (Cooperative Admission, Micro-Batching & Opt-In Scheduler Tracing)** — delivers shared CPU + transient-memory admission with forward-progress anti-deadlock guarantee, micro-batched body/borrow dispatch, linker thread coordination, and zero-overhead opt-in `0.2-detail` scheduler tracing; note that baseline Agni already ran persistent frontend pools + LPT CGU codegen at 98% utilization (`7.84/8` busy workers on `-j 8`), so fixed-core wall delta on cold large builds is `-1.78%` (`-j 4`) to `-1.70%` (`-j 16`) with `+0.30%` single-worker overhead (`<= 5%` guard met) and `-0.95%` small-project guard.
- **Baseline:** Frozen `build-p00-baseline/agni.exe` (`2ca65512e`, SHA-256 `0C43E35FE1E16CBEE9082F18841AD31247875501BECEB6C73B449EEF672448D6`)
- **Host / Toolchain:** Windows 11 x64 (`AMD64`), i9-13900K (24C/32T), 63.7 GiB RAM, Clang/LLVM 23.1.1

## 1. Changes Delivered

1. **Shared Cooperative CPU + Transient-Memory Admission Budget (`src/base/concurrency/AdmissionBudget.{hpp,cpp}`):**
   - `ResourceClass`: `General` (2 MiB), `FrontendBody` (4 MiB), `BorrowCheck` (4 MiB), `FastCodegen` (8 MiB), `LlvmCodegen` (48 MiB), `Linker` (128 MiB).
   - `AdmissionBudget::Acquire(cls, requestedWorkers, readyTasks)` returns RAII move-only `AdmissionLease`: computes `admitted = min(requested, readyTasks, availCpu, availBytes / taskBytes)` with zero/overflow guards and a **forward-progress guarantee** (if `activeCpu == 0 && rawWant > 0`, always admits 1 worker so tight budgets never deadlock).
   - `LinkerThreadBudget(requestedThreads)` coordinates external `lld-link`/`ld.lld` concurrency within the cooperative CPU budget while preserving `-j 1` and Windows debug PDB single-group affinity invariants.
   - Configurable kill switches: `AGNI_INTERNAL_COOP_ADMISSION=on|off` (default `on`), `AGNI_INTERNAL_MICRO_BATCH=on|off` (default `on`), `AGNI_INTERNAL_TRANSIENT_MEM_MIB=<N>`.
2. **Zero-Overhead Opt-In Scheduler Tracing (`src/base/concurrency/SchedulerTrace.{hpp,cpp}`, `src/Noop.cpp`, `src/driver/FileSession.cpp`):**
   - `SchedulerTraceEnabled()` caches `AGNI_INTERNAL_SCHED_TRACE` in a single atomic load (refreshed once per request in `ResetSchedulerTraceForRequest()`), incurring zero clock/lock overhead when disabled.
   - Records per-stage `StageScheduleRecord` (`stage`, `resource_class`, `requested_workers`, `admitted_workers`, `peak_active_workers`, `tasks_total`, `batches_dispatched`, `queue_wait_us`, `work_us`, `wall_us`, `idle_worker_us`, `critical_task_us`, `bytes_reserved`, `local_fallbacks`, `failures`, `micro_batched`).
   - Emits `"scheduler"` inside schema `"0.2-detail"` (`Timings::DetailJson()`); schema `"0.2"` (`Timings::Json()`) is byte-unchanged.
3. **Micro-Batched `RunPoolEx` & Stage Wiring (`src/base/concurrency/WorkerPool.{hpp,cpp}`, `src/sema/body/Dispatch.hpp`, `src/analysis/BorrowPass.cpp`, `src/driver/EmitBatch.cpp`, `src/driver/NativeCommand.cpp`):**
   - `RunPoolEx` acquires cooperative `AdmissionLease`, guards calling-thread serial/clamped/start-failed fallbacks with `PoolTaskGuard` so nested submissions run locally without acquiring nested leases (zero deadlock), and micro-batches tiny index ranges (`clamp(count / (admitted * 8), minBatch, maxBatch)`) while strictly preserving lowest-failed-index stop semantics (Drill 16).
   - Wired `bodies` (`FrontendBody`, batch 1..32, early stop on `ThreadBailKind::Cancelled`), `borrow` (`BorrowCheck`, batch 1..4, LPT + rollback/serial retry preserved), `codegen_fast` (`FastCodegen`, batch 1..4), `codegen_llvm` (`LlvmCodegen`, batch 1, LPT + `WarmLlvmParallelEmit`), and `link` (`Linker` lease + thread cap + trace).
4. **Tests (`tests/concurrency/AdmissionBudgetTests.cpp`, `tests/test_p10_parallel_scalability.py`, `cmake/tests/Benchmarks.cmake`):**
   - C++ unit suite `admission-budget-tests` (6 tests: concurrent permit/memory conservation, memory clamping, forward-progress anti-deadlock, nested pool non-deadlock, failure/cancellation permit drain, micro-batching completeness + trace capture).
   - Live E2E suite `p10-parallel-scalability` (4 tests: `-j 1/4/8` & kill-switch determinism on valid + error programs, `0.2-detail` `"scheduler"` JSON verification, tight `64 MiB` transient memory budget clamping without deadlock, 4 concurrent multi-project builds).

## 2. Correctness & Architecture Verification

- `python -I scripts/check_compiler_layers.py`: **PASS** (`1388 inputs, 43 owners, 8675 edges`).
- Release build (`./scripts/build.ps1 -Configuration Release -BuildDirectory build-release -SkipTests`): **0 warnings, 0 errors**.
- CTests (`build-release`):
  - `admission-budget-tests`: **PASS** (0.04s)
  - `p10-parallel-scalability`: **PASS** (19.55s)
  - `perf-gate`: **PASS** (exact counter match)
  - `p06-dep-snapshots`: **PASS** (11.10s)
  - `p09-pgo-and-lto`: **PASS** (22.19s)
- `AGNI_BIN=build-release/agni.exe python -I tests/test_timings_detail.py`: **PASS** (5/5).

## 3. Live Scaling Sweep & Resource Evidence

48-module, 1,441-function, 16,134-LOC `--release --debug=none --no-daemon --offline` project, 5 interleaved paired samples per `-j N` comparing `build-release/agni.exe` vs frozen `build-p00-baseline/agni.exe`:

| `-j N` | P00 Wall (ms) | Cand Wall (ms) | Delta vs P00 | Paired Ratio | Cand Speedup (`T1/TN`) | Cand Efficiency | Cand `codegen_llvm` (ms) | Peak RSS P00 / Cand (MiB) |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `-j 1` | 4,661.57 | 4,675.76 | **+0.30%** | 0.9894 | 1.00x | 1.000 | 3,615.81 | 157.1 / 161.0 |
| `-j 2` | 3,028.38 | 3,018.63 | **-0.32%** | 0.9985 | 1.55x | 0.774 | 2,046.72 | 196.8 / 197.1 |
| `-j 4` | 1,884.39 | 1,850.91 | **-1.78%** | 0.9745 | 2.53x | 0.632 | 1,001.20 | 213.0 / 214.5 |
| `-j 8` | 1,354.75 | 1,375.43 | +1.53% | 1.0171 | **3.40x** | 0.425 | **519.82 (6.96x)** | 246.3 / 245.9 |
| `-j 16` | 1,161.21 | 1,141.42 | **-1.70%** | 0.9716 | **4.10x** | 0.256 | **317.47 (11.39x)** | 290.4 / 292.6 |

- **Scheduler trace at `-j 8` (`AGNI_INTERNAL_SCHED_TRACE=1`):** `active_cpu_permits = 0`, `active_transient_bytes = 0`, `peak_cpu_permits = 10`, `peak_transient_bytes = 384 MiB`, `codegen_llvm` `work_us = 3,830,238` / `wall_us = 488,720` (**7.84x / 8.0 = 98% worker utilization**), `link` `wall_us = 106,504` (serial tail).
- **Concurrent multi-project builds (`-j 4` each, 48-module project):**
  - 1 project: `2,053.6 ms` (`2,053.6 ms/proj`)
  - 2 concurrent projects: `2,074.1 ms` (**`1,037.0 ms/proj`**, 1.98x throughput)
  - 4 concurrent projects: `2,432.5 ms` (**`608.1 ms/proj`**, 3.38x throughput)
- **Small-project guard (1-module `O0 -j 8`):** P00 `521.27 ms` -> Cand `516.32 ms` (**`-0.95%`**, zero regression).

## 4. Rollback & Unverified Items

- Disable independently via `AGNI_INTERNAL_COOP_ADMISSION=off`, `AGNI_INTERNAL_MICRO_BATCH=off`, `AGNI_INTERNAL_SCHED_TRACE=0`, or serial `-j 1`.
- **Not verified live:** Linux `sysconf(_SC_PHYS_PAGES)` + TSan/ASan/UBSan C++ host sanitizers (host is Windows x64 MSVC/Clang-cl without Linux TSan).
