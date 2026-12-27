# P04 — Daemon and Memory Budgets

> Status — implemented. Reviewed at `8fb5ebb21`.

## Phase and decision
- **Phase / Change ID:** P04 (Daemon retained-cache budgets, owner-attributed segmented LRU, immutable generation leases, cancellation checkpoints, warm-eligibility reason instrumentation)
- **Tested revisions:** Baseline `2ca65512e24cbc969f4aa1656b9e93223deea6b7` (frozen `build-p00-baseline/agni.exe`, SHA-256 `0C43E35FE1E16CBEE9082F18841AD31247875501BECEB6C73B449EEF672448D6`) vs candidate working tree on `agni_compiler_architecture` (parent `7eb514010`)
- **Effective feature state:** `AGNI_DAEMON_PROFILE=balanced` (2 GiB combined / 512 MiB per worker across default 4 workers), `AGNI_DAEMON_BUDGET_MODE=enforce` (90% high watermark trim -> 75% low watermark, 100% admission cap without blocking compilation), `AGNI_DAEMON_MAX_RSS_MIB=1024` preserved. Independent switches: `AGNI_DAEMON_PROFILE=low|balanced|performance|workstation`, `AGNI_DAEMON_CACHE_BUDGET=<size>`, `AGNI_DAEMON_BUDGET_MODE=enforce|accounting|off`, `AGNI_DAEMON_CACHE_DISABLE=<csv>`.
- **Decision:** **Adopt.**
- **Primary workload & hypothesis:** Repeated `classic-10k` non-root private-body checks under resident daemon (`--daemon`) vs primed disk-only (`--no-daemon`) and frozen P00, plus 1,000-request bounded-working-set soak. Hypothesis: owner-attributed segmented LRU retention budgets with RAII generation leases keep idle retained bytes within target with zero pin leaks and zero cross-workspace state while achieving >=90% resident program reuse and >=20% p95 latency reduction vs primed disk-only.
- **Source locations & invariants changed:**
  - Budget profiles, OS/cgroup/job limit queries, segmented LRU: `src/daemon/DaemonBudget.{hpp,cpp}`, `src/daemon/Lru.hpp`
  - Owner-attributed accounting, 90%->75% trim, 100% admission cap, RAII `WarmPinGuard` / `WarmProgramLease`, stale-publish suppression, target/COFF pool accounting: `src/daemon/DaemonCache.{hpp,cpp}`, `src/daemon/WarmProgram.hpp`, `src/backend/llvm/{Emit.hpp,TargetPool.cpp}`, `src/driver/{LlvmSession.cpp,CoffCache.cpp}`
  - Wire protocol backward-compatible status extension, JSON/human status reporting, CLI `--budget-profile` / `--cache-budget`, graceful stop/cancel propagation: `src/Daemon.{hpp,cpp}`, `src/daemon/{WireProtocol.cpp,ClientSession.cpp,ServerLoop.cpp,CompileWorker.cpp,ServerSpawn.cpp}`, `src/driver/DaemonRequest.cpp`, `src/cli/DaemonCommand.cpp`
  - Warm-eligibility reason instrumentation (18 exact static categories, zero eligibility rules relaxed), lease plumbing, cancellation checkpoints (`after_parse`, `after_warm`, `before_publish`), `0.2-detail` `daemon_budget` snapshot (schema `0.2` untouched): `src/driver/{WarmRecheck.hpp,WarmRecheck.cpp,WarmStore.cpp,FileSession.cpp}`, `src/Noop.cpp`
  - Build wiring, layer registry & tests: `cmake/CompilerTargets.cmake`, `cmake/tests/{Unit.cmake,Benchmarks.cmake}`, `docs/architecture/compiler-sources.csv`, `tests/daemon/DaemonBudgetTests.cpp`, `tests/test_p04_daemon_budgets.py`, `tests/test_timings_detail.py`
- **Evidence & reproducible commands:**
  - `python -I scripts/check_compiler_layers.py` (`1361 inputs, 43 owners, 8572 edges`, PASS)
  - `./scripts/build.ps1 -Configuration Release -BuildDirectory build-release -SkipTests` (0 warnings, 0 errors)
  - `ctest --test-dir build-release -C Release --output-on-failure -R "^(daemon-budget-tests|daemon-cache-requests|p04-daemon-budgets|perf-daemon-warm|p02-incremental-check|p03-fn-reuse|perf-gate|check-manifest-tests|fn-summary-tests|fn-reuse-plan-tests)$"` (10/10 PASS)
  - `AGNI_BIN=build-release/agni.exe python -I tests/test_timings_detail.py` (5/5 PASS)
  - Raw paired + 1,000-request soak output archived at `scratch/p04-eval/p04_eval_results.json`
- **Not verified live:**
  - 8-hour continuous mixed-workload soak (deferred to long-running CI/release qualification; 1,000-request live soak under both `balanced` and `256KiB` caps verified locally).
  - Linux `/sys/fs/cgroup` memory limit reading (host is Windows 11 x64; Windows `GlobalMemoryStatusEx` + `QueryInformationJobObject` verified live returning `68,387,885,056` bytes).

## Measurements

Host: Windows 11 x64, Intel i9-13900K (24C/32T), 63.7 GiB RAM, Clang/LLVM 23.1.1. Randomized 3-arm interleaved 15-pair evaluation on `classic-10k` (`seed=1`) non-root private-body check edits, plus 1,000-request soak (`800` edits + `200` identical tail checks).

| Workload and configuration | Baseline | Candidate | Paired reduction | Tail (p95) | Resident reuse | Memory & pins | Correctness |
|---|---:|---:|---|---|---|---|---|
| `classic-10k` private-body check (`--daemon` vs primed `--no-daemon`, 15 pairs) | 143.53 ms median / 157.56 ms p95 | 65.38 ms median / 117.39 ms p95 | ratio `0.4571` (**-54.3%**) | **-25.49%** (meets >=20% goal) | `20/20` (**100%**) program reuses (87.1 MB saved) | 5.77 MiB retained, 103 MiB RSS, `pinned_count=0` | 15/15 exit 0, `0.2-detail` verified 5/5 |
| `classic-10k` private-body check (`--daemon` vs frozen P00 `--no-daemon`, 15 pairs) | 156.21 ms median / 182.89 ms p95 | 65.38 ms median / 117.39 ms p95 | ratio `0.4149` (**-58.5%**) | **-35.81%** | `20/20` (**100%**) | `pinned_count=0`, 0 trims/evictions under 512 MiB cap | `perf-gate` EXACT MATCH |
| 1,000-request soak (`balanced`, 512 MiB/worker cap) | — | 29.16 ms median | — | 53.40 ms p95 | `801/801` (**100%**) edit reuses | Tail 200: `entries 10..11`, `retained 133.9..137.5 KiB`, `RSS 31..31 MiB`, `pinned_count=0` | 1,000/1,000 exit 0 |
| 1,000-request soak (`AGNI_DAEMON_CACHE_BUDGET=256KiB`, 1 worker) | — | 32.45 ms median | — | 53.07 ms p95 | `801/801` (**100%**) edit reuses | Tail 200: `entries 10..11`, `retained 137.5 KiB <= 256 KiB`, `RSS 30..30 MiB`, `pinned_count=0` | 1,000/1,000 exit 0 |

## Verification and release
- **Clean oracle & cross-workspace isolation (`p04-daemon-budgets`):** Alternated small (2-module) and large (12-module) workspaces with identical relative filenames (`src/main.agni`, `src/lib.agni`) across `check` and `build --debug=none` through one resident daemon; verified stdout/stderr/exit codes and compiled binary outputs match fresh `--no-daemon --no-incremental` oracle.
- **Tight-cap eviction & mode switches:** Verified 256 KiB cap forces trimming/eviction with idle `retained_bytes <= worker_target_bytes` and `pinned_count == 0`; verified `accounting` (0 trims), `off` (0 retained, compilation succeeds), and `AGNI_DAEMON_CACHE_DISABLE=programs` (0 program entries, compilation succeeds).
- **Generation races & cancellation (`daemon-budget-tests` + `p04-daemon-budgets`):** Verified stale-generation publish suppression (`stale_publish_suppressed` incremented, newer generation intact); verified live `after_warm` and `before_publish` cancellation checkpoints exit 130, leak 0 pins, poison 0 caches, and recover cleanly on subsequent check.
- **Warm-eligibility instrumentation:** Verified `0.2-detail` emits `reason_histograms.warm_ineligible_reason.lint_or_doc` and `daemon_budget` while keeping schema `0.2` and `perf-gate` counter map unchanged.
- **Rollback switches:** `AGNI_DAEMON=off` / `--no-daemon` disables daemon completely; `AGNI_DAEMON_BUDGET_MODE=off` disables new retention; `AGNI_DAEMON_BUDGET_MODE=accounting` disables trim/eviction enforcement; `AGNI_DAEMON_CACHE_DISABLE=<owners>` disables individual cache classes.
- **Next dependency ready:** P05 (Generics and partitioning).
