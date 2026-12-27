# Phase P00: Measurement, Profiling, and Frozen Baseline Report

> Status — implemented. Reviewed at `0d7b1a5a1`.

### Phase and decision
- **Phase ID / Change ID:** P00 (`p00-measurement-baseline`)
- **Tested revision:** `2ca65512e24cbc969f4aa1656b9e93223deea6b7` (`agni_compiler_architecture`)
- **Decision:** `adopt` (measurement harnesses, 500K & mixed fixtures, Appendix B/C evidence tooling, opt-in `0.2-detail` companion timings; zero production behavior change)
- **Primary workload & hypothesis:** Establish frozen Release baseline (`build-p00-baseline/agni.exe`, SHA-256 `0c43e35fe1e16cbee9082f18841ad31247875501beceb6c73b449eef672448d6`), prove A/A repeatability and nonzero generic events on mixed fixture, and verify zero schema `0.2` or CPU regression from opt-in P00.3 instrumentation.
- **Host:** Windows 11 x64 (`AMD64`), 13th Gen Intel Core i9-13900K (24P+E / 32T), 63.69 GiB RAM, Clang/LLVM 23.1.1, CMake 4.2.1, Ninja 1.13.2, Python 3.13.14.
- **Missing cells:** Linux x64 host measurements (Windows x64 measured here); external `spindle` repo (not cloned locally; pinned commit `d2410f94` recorded in `benchmarks/performance/corpus-manifest.json`); 1M scale run deferred to promotion sweeps.

### Measurements (Frozen Baseline A/A & P00.3 Candidate Verification)

| Workload and configuration | Baseline median | Candidate median | Paired CPU ratio | Wall ratio | Correctness |
|---|---:|---:|---:|---:|---|
| `perf_gate` exact counters (`10k`, O0 `--debug=none`) | match | match | — | — | PASS (cold/noop/one-body/public) |
| `perf_gate --timed` (15 pairs, P00.3 vs frozen base, `10k` O0 `noop`) | 104 ms | 108 ms | 1.0102 | 1.0234 | PASS (`<= 1.05`) |
| `perf_gate --timed` (15 pairs, P00.3 vs frozen base, `10k` O0 `one-body`) | 296 ms | 274 ms | 0.9308 | 0.9477 | PASS (`<= 1.05`) |
| `perf_gate --timed` (15 pairs, P00.3 vs frozen base, `10k` O0 `cold`) | 579 ms | 584 ms | 1.0167 | 1.0371 | PASS (`<= 1.05`) |
| `builds` A/A (`10k` O0 `--debug=full`, 5 pairs) `cold` / `one-body` / `noop` | 1382 / 518 / 145 ms | 1328 / 506 / 142 ms | 0.915 / 0.996 / 0.980 | 1.125 / 1.199 / 1.036 | PASS |
| `builds` A/A (`10k` O2 `--debug=none`, 5 pairs) `cold` / `one-body` / `public` | 3403 / 543 / 711 ms | 3412 / 550 / 705 ms | 1.001 / 0.995 / 0.986 | 1.050 / 1.010 / 0.999 | PASS |
| `builds` A/A (`vortex` O0, 5 pairs) `one-body` / `new-instance` / `test-body` | 57.4s / 58.2s / 47.0s | 58.1s / 57.1s / 48.4s | 0.992 / 1.029 / 1.007 | 0.989 / 1.043 / 1.050 | PASS |
| `runtime` pinned CPU 0 (`hash` / `particle`) | 269.89 / 362.20 ms | — | — | — | PASS |
| `runtime` pinned CPU 0 (`struct_step` / `result_try` / `optional`) | 252.53 / 146.03 / 187.07 ms | — | — | — | PASS (`enum_match` `::` syntax fixed) |
| `runtime` pinned CPU 0 (`simd_dot` / `simd_saxpy` / `simd_utf8` / `simd_matmul`) | 381.5 / 724.1 / 650.8 / 606.6 ms | — | — | — | PASS |

### Verification and release
- **Clean oracle & unit tests:** `test_corpus_manifest.py` (6/6), `test_gen_mixed_project.py` (4/4 live incl. nonzero `instances_created` & `user_instances_created` delta on `new-instance`), `test_benchmark_checks.py` (10/10 + live mixed oracle check), `test_perf_evidence.py` (26/26), `test_timings_detail.py` (5/5 live), `test_run_p00_baseline.py` (8/8).
- **Focused CTest (8/8):** `l4-2-effect-replay`, `l5-3-decl-only-std`, `l4-2b-partition-memo`, `l4-3-instance-verdict-cache`, `l4-9-pkg-snapshot`, `l4-4-split-surface`, `perf-gate`, `perf-daemon-warm` all PASS.
- **External corpus audited read-only:** `grain` (`6b99a3f0c5b9`), `kiln` (`82a5876b158c`), `rhift` (`3321215bd967`), `veyl` (`702c6934bd5b`), `vortex-crux` (`05ba0e5943bf`), `warp` (`1e3bcabe6f40`).
- **Schema & rollback:** Timings schema `0.2` and `perf_gate.py` counters untouched; companion `0.2-detail` sidecar gated strictly behind `AGNI_INTERNAL_TIMINGS_DETAIL=1`.
- **Next dependencies ready:** P01 (Compiler executable & data layout) and P02 (Incremental check fast path) can share the frozen P00 baseline.
