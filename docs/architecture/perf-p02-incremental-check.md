# Phase P02: Incremental Check Fast Path Report

> Status — implemented. Reviewed at `50a40a367`.

### Phase and decision
- **Phase ID / Change ID:** P02 (`p02-incremental-check-manifest`)
- **Tested revision:** `31fa0c2ab` + P02 changes (`agni_compiler_architecture`)
- **Decision:** `adopt` (domain-separated `agni-check-manifest 1` under `check-cache-1/` with `AGNI_INTERNAL_CHECK_CACHE=off|observe|verify|use`, default `use`, shared by file driver and project driver in-process shortcut)
- **Primary workload & hypothesis:** Repeated unchanged clean `agni check` avoids lex/parse/sema/borrow work completely (0 bodies checked, 0 borrow runs, 0 CGUs built), targeting >=50% warm-disk wall-time reduction while preserving exact diagnostic/stdout/stderr/exit parity and full invalidation soundness (Drill 01, Drill 09, Drill 10, Drill 11, Drill 12).
- **Source locations changed:** `src/cache/CheckManifest.{hpp,cpp}`, `src/driver/CheckCache.{hpp,cpp}`, `src/Noop.{hpp,cpp}`, `src/driver/FileSession.cpp`, `src/driver/CheckedActions.cpp`, `src/driver/FileRequest.cpp`, `src/cli/ProjectBuild.cpp`, `src/cli/ProjectOptions.cpp`, `src/cli/CompilerTransport.{hpp,cpp}`, `cmake/CompilerTargets.cmake`, `cmake/tests/{Unit,Benchmarks}.cmake`, `docs/architecture/compiler-sources.csv`, `tests/CheckManifestTests.cpp`, `tests/test_p02_incremental_check.py`.
- **Missing cells:** Linux x64 host measurements; resident-daemon check rows (measured separately in P04); warning-bearing cached checks (intentionally bypassed in P02 first qualification).

### Measurements (Windows x64 i9-13900K, 15 paired samples, daemon OFF, stock Release vs Frozen P00)

| Workload (`agni check`, `--no-daemon`) | Scenario | Baseline median (wall / CPU) | Candidate median (wall / CPU) | Paired wall ratio (reduction) | Paired CPU ratio (reduction) | Clean oracle |
|---|---|---:|---:|---:|---:|---|
| `classic-10k` | `cold` | 192.5 / 379.1 ms | 196.8 / 389.1 ms | 0.9867 (-1.3%) | 1.0142 (+1.4%) | PASS |
| `classic-10k` | `warm-disk` | 194.9 / 374.5 ms | **61.6 / 70.0 ms** | **0.3073 (-69.3%)** | **0.1888 (-81.1%)** | PASS (0 bodies, 0 borrows) |
| `classic-10k` | `private-edit` | 180.7 / 367.7 ms | 191.0 / 386.5 ms | 1.0669 (+6.7%) | 1.0517 (+5.2%) | PASS |
| `mixed` (generics/async/closures/drop) | `cold` | 289.2 / 535.4 ms | 309.2 / 573.2 ms | 1.0454 (+4.5%) | 1.0567 (+5.7%) | PASS |
| `mixed` (generics/async/closures/drop) | `warm-disk` | 371.7 / 615.1 ms | **51.8 / 73.2 ms** | **0.1369 (-86.3%)** | **0.1168 (-88.3%)** | PASS (0 bodies, 0 borrows) |
| `mixed` (generics/async/closures/drop) | `private-edit` | 336.3 / 593.8 ms | 351.0 / 621.5 ms | 1.0568 (+5.7%) | 1.0559 (+5.6%) | PASS |

*Note on private-edit / cold publish overhead (~10–20 ms):* `PublishCheckCache` currently re-digests all tracked files on disk before atomic write (`FileProductDigest`) to guard against mid-check file races; P03/P06 will reduce edit-path recheck work well below baseline.

### Verification and release
- **Unit & differential tests:** `check-manifest-tests` PASS (MAC domain separation, byte-flip, truncation, overflow, unsorted/duplicate rejection, version checks); `p02-incremental-check` 9/9 PASS (direct file + package: Drill 01 repeat/JSON-text switch/bypasses, Drill 09 same-size+mtime/shadow module/rename/dep/target/features, Drill 10 warnings/deny-warnings/error/repair, Drill 11/12 truncation/bitflip/check-build isolation, `off|observe|verify|use` modes); `perf-gate` EXACT MATCH; `perf-daemon-warm` PASS; `check_compiler_layers.py` PASS.
- **Rollback & controls:** `AGNI_INTERNAL_CHECK_CACHE=off|observe|verify|use` independently disables or verifies check-manifest reuse; stored under isolated `check-cache-1/` namespace (`agni-check-manifest 1`) with zero impact on build `input-manifest` or timings schema `0.2`.
- **Next dependency ready:** P03 (Function-level semantic reuse) builds on P02 identity/invalidation contracts and `check` integration.
