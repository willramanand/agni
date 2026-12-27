# Phase P03: Function-Level Semantic Reuse Report

> Status — implemented. Reviewed at `7eb514010`.

### Phase and decision
- **Phase ID / Change ID:** P03 (`p03-function-level-semantic-reuse`)
- **Tested revision:** `50a40a367` + P03 changes (`agni_compiler_architecture`)
- **Decision:** `adopt` (MAC-authenticated `agni-fn-summary 1` under `fn-summary-1/` with Tarjan SCC invalidation, Stage A/B/C eligibility, `AGNI_INTERNAL_FN_REUSE=off|observe|verify|use`, default `use` on `check`, default `off` on `build` to preserve `perf_gate` & lowering materialization)
- **Primary workload & hypothesis:** On an edited module in `agni check`, skip typechecking, borrow-checking, receiver-view inference, and pinning for unchanged eligible functions while invalidating edited bodies, changed ownership/declaration surfaces, and whole cyclic SCCs.
- **Source locations changed:** `src/cache/FnSummary.{hpp,cpp}`, `src/cache/FnReusePlan.{hpp,cpp}`, `src/model/Function.hpp`, `src/model/BodySummaries.{hpp,cpp}`, `src/sema/check/BodyScheduling.cpp`, `src/analysis/BorrowPass.cpp`, `src/borrow/ReceiverViews.cpp`, `src/borrow/Pinning.cpp`, `src/cache/Summary.cpp`, `src/driver/SummaryPlan.{hpp,cpp}`, `src/driver/CheckedActions.{hpp,cpp}`, `src/driver/FileSession.cpp`, `src/Noop.{hpp,cpp}`, `cmake/CompilerTargets.cmake`, `cmake/tests/{Unit,Benchmarks}.cmake`, `docs/architecture/compiler-sources.csv`, `tests/FnSummaryTests.cpp`, `tests/FnReusePlanTests.cpp`, `tests/test_p03_fn_reuse.py`, `tests/test_p02_incremental_check.py`.
- **Missing cells:** Linux x64 host measurements; `agni build` lowered-CGU body materialization (Stage A/B/C enabled for `check`, `build` remains `off` by default); Stage D/E generics/closures/async function-level reuse (addressed with P05).

### Measurements (Windows x64 i9-13900K, daemon OFF, stock Release vs Frozen P00)

| Workload (`agni check`, `--no-daemon`) | Metric | Baseline / Off | Candidate (P03 `use`) | Reduction | Clean oracle |
|---|---|---:|---:|---:|---|
| 100-leaf single-file check (1 uncalled leaf edit) | `bodies_checked` / `borrow_runs` | 101 / 101 | **1 / 1** | **-99.0%** | PASS (99 adopted hits) |
| 100-leaf single-file check (1 called leaf edit) | `bodies_checked` / `borrow_runs` | 101 / 101 | **2 / 2** | **-98.0%** | PASS (99 adopted hits) |
| `classic-10k` private-body edit (counters) | `bodies_checked` / `borrow_work` | 361 / 384,441 | **11 / 14,087** | **-97.0% / -96.3%** | PASS (350/361 adopted) |
| `mixed` private-body edit (eligible bodies) | predicted / adopted hits | 0 / 0 | **139 / 95** of 141 | **98.6% pred / 67.4% adopt** | PASS |
| `classic-10k` `private-edit` (15 pairs wall / CPU) | median wall / CPU | 169.5 / 340.6 ms | **143.6 / 198.7 ms** | **-12.9% wall / -40.2% CPU** | PASS |
| `classic-10k` `warm-disk` (15 pairs wall / CPU) | median wall / CPU | 146.6 / 296.3 ms | **45.4 / 52.7 ms** | **-69.3% wall / -82.2% CPU** | PASS |
| `classic-10k` `cold` (15 pairs wall / CPU) | median wall / CPU | 220.0 / 417.5 ms | 247.5 / 454.3 ms | +14.6% wall / +9.3% CPU | PASS (initial publish cost) |

*Tradeoff noted:* Cold check pays ~27 ms on `classic-10k` to compute pre-check digests and serialize the initial 552 KiB `fn-summaries` file; subsequent private edits save ~142 ms CPU (-40.2%) and cut borrow work by -96.3%.

### Verification and release
- **Unit & differential tests (7/7 CTest PASS):** `fn-summary-tests` (MAC, tamper, bounds, domain separation), `fn-reuse-plan-tests` (Tarjan SCC cycles, diamond, ownership key, Stage C non-projection), `p03-fn-reuse` (100-leaf exit gate, diamond/SCC, D03 borrow provenance, D04–D07 invalidation, mixed & classic-10k reduction, `off|observe|verify|use`, corruption fallback/recovery), `check-manifest-tests`, `p02-incremental-check`, `perf-gate` (EXACT MATCH), `perf-daemon-warm`.
- **Architecture & layers:** `check_compiler_layers.py` PASS (`1359 inputs, 43 owners, 8556 edges`); pre-check `PlannedFnMeta` passed directly into `CollectFunctionSummaries` guarantees pre/post-check digest parity by construction.
- **Rollback & controls:** `AGNI_INTERNAL_FN_REUSE=off|observe|verify|use` independently disables or verifies function-level reuse without affecting `check-cache-1/` or build `summaries`.
- **Next dependency ready:** P04 (Daemon and memory budgets) builds on P02/P03 record ownership.
