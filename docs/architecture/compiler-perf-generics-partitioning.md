# P05 — Generics and Partitioning

> Status — implemented. Reviewed at `b2d99d234`.

## Phase and decision
- **Phase / Change ID:** P05 (Specialization cost separation, per-instance & per-generation substitution canonicalization, single-flight concurrent specialization dedup, incremental demand graph + verify mode, MAC-authenticated delta CGU key recomputation, guarded safe unused-type-param body sharing prototype)
- **Tested revisions:** Baseline `2ca65512e24cbc969f4aa1656b9e93223deea6b7` (frozen `build-p00-baseline/agni.exe`, SHA-256 `0C43E35FE1E16CBEE9082F18841AD31247875501BECEB6C73B449EEF672448D6`) vs candidate working tree on `agni_compiler_architecture` (parent `8fb5ebb21`)
- **Effective feature state:**
  - Substitution canonicalization & single-flight dedup: **enabled**
  - Delta CGU key recomputation (`AGNI_INTERNAL_CGU_KEY_DELTA=off|verify|use`): **default `use`**
  - Demand graph verify (`AGNI_INTERNAL_VERIFY_DEMAND_GRAPH=1`): **opt-in verification mode**
  - Safe unused-type-param code-body sharing (`AGNI_INTERNAL_GENERIC_BODY_SHARING=off|observe|use`): **default `off`** (independent guarded experiment per P05)
- **Decision:** **Adopt** (core P05.1–P05.5 enabled; P05.6 body sharing retained disabled by default behind runtime guard).
- **Primary workload & hypothesis:** Generic-heavy builds (`vortex` 771k lines / 1,500 modules / 12 packages; 1/10/50/100 Spindle-like generic ECS systems; `classic-10k` `one-body` & `public`). Hypothesis: separating reuse attribution, memoizing substitutions, deduplicating concurrent replay, and delta-recomputing CGU base keys cuts `partition_keys_recomputed` by >=50% on private edits and improves `vortex` incremental `new-instance` and `one-body` compile times with zero stale keys.
- **Source locations & invariants changed:**
  - Specialization telemetry, substitution caches, concurrent single-flight dedup (`SpecializationDedup`), memo worker scaling (64-job threshold): `src/partition/{SpecializationStats.hpp,SpecializationDedup.hpp,SpecializationDedup.cpp,Partition.hpp,Instantiator.hpp,Instantiator.cpp,CreateInstance.cpp,MemoClone.cpp,Substitution.cpp,MemoWorkers.cpp,MemoReplay.cpp}`
  - Incremental demand graph (`DemandGraph`, Tarjan SCC cyclic pruning, root/edge delta verification) & guarded unused-type-param body sharing (`BodySharing`, strict Drill 15 observability/debug/export/address-taken/reflection/layout guards): `src/partition/{DemandGraph.hpp,DemandGraph.cpp,BodySharing.hpp,BodySharing.cpp,Reachability.hpp,Reachability.cpp}`
  - MAC-authenticated delta CGU base-key cache (`agni-cgu-key-delta 1`, `cgu-key-delta.v1`, `verify` full-comparison mode, shared `ComputeSingleCguBaseKey`): `src/cache/{CguKeyDelta.hpp,CguKeyDelta.cpp,CguKeys.hpp,CguKeys.cpp}`
  - Driver wiring, `0.2-detail` `"generics"` telemetry (schema `0.2` counters preserved; `windows-amd64` `expected.json` re-recorded for accepted `partition_keys_recomputed` reduction): `src/driver/{ArtifactValidation.cpp,InstanceVerdict.cpp,PartitionInputs.cpp,PartitionPlan.cpp,FileSession.cpp}`, `src/Noop.{hpp,cpp}`, `benchmarks/perf-gate/expected.json`
  - Build wiring, layer registry & tests: `cmake/CompilerTargets.cmake`, `cmake/tests/{Unit.cmake,Benchmarks.cmake}`, `docs/architecture/compiler-sources.csv`, `tests/partition/GenericsPartitionTests.cpp`, `tests/test_p05_generics_partition.py`, `tests/test_l4_2b_partition_memo.py`
- **Evidence & reproducible commands:**
  - `python -I scripts/check_compiler_layers.py` (`1370 inputs, 43 owners, 8607 edges`, PASS)
  - `./scripts/build.ps1 -Configuration Release -BuildDirectory build-release -SkipTests` (0 warnings, 0 errors, 221 targets)
  - `ctest --test-dir build-release -C Release --output-on-failure -R "^(p05-generics-unit-tests|p05-generics-partition|verdict-dependencies|l4-2b-partition-memo|l4-3-instance-verdict-cache|perf-gate|perf-gate-tests|p04-daemon-budgets|p03-fn-reuse|p02-incremental-check)$"` (10/10 PASS)
  - Raw Vortex & 1–100 system scaling JSONs archived at `scratch/p05-eval/{vortex.json,p05_scaling.json}`
- **Not verified live:**
  - Upstream `spindle` repo is not cloned locally (pinned `d2410f94`); measured with deterministic 1/10/50/100 Spindle-like generic ECS systems fixture + official 771k-line `vortex` generator.
  - Vortex 5-pair run executed under background host contention (`cpu_percent=48–93%`, external `agni` processes); `cpu_ratio_median` uses exact Windows process cycle time (`windows-process-cycle-time`), and 15-sample quiet-host Vortex re-measurement is deferred to P11 qualification.

## Measurements

Host: Windows 11 x64, Intel i9-13900K (24C/32T), 63.7 GiB RAM, Clang/LLVM 23.1.1.

### 1. Vortex (771,676 lines, 1,500 modules, 12 packages, O0, `--debug=none`, 5 interleaved pairs vs frozen P00)

| Scenario | P00 Baseline (median wall / CPU) | P05 Candidate (median wall / CPU) | Paired Wall Ratio | Paired CPU Ratio | Correctness |
|---|---:|---:|---:|---:|---|
| `vortex O0 one-body` | 19,713 ms / 44,929 ms | 17,685 ms / 42,115 ms | `0.9607` (**-10.3% med wall**) | `0.9959` (**-6.3% med CPU**) | 5/5 exact exit match `[33,185,3,134,145]` |
| `vortex O0 new-instance` | 17,814 ms / 43,763 ms | 15,554 ms / 39,363 ms | `0.9533` (**-12.7% med wall**) | `0.9522` (**-10.1% med CPU**) | 5/5 exact exit match `[139,69,185,199,70]` |

### 2. Delta CGU Key Recomputation & 1/10/50/100 Generic ECS Scaling (O0, `--debug=none`, vs frozen P00)

| Fixture & edit | Baseline `partition_keys_recomputed` | Candidate `partition_keys_recomputed` | Key reduction | `keys_delta_reused` | Cold subst cache hits | Same-req dedup hits |
|---|---:|---:|---:|---:|---:|---:|
| `classic-10k` `one-body` (`perf-gate`) | 21 | **1** | **-95.2%** (meets >=50% goal) | 20 | — | — |
| `classic-10k` `public` (`perf-gate`) | 21 | **3** | **-85.7%** | 18 | — | — |
| Generic ECS `1` system private edit | 3 | **1** | **-66.7%** | 2 | 32 / 136 (23.5%) | 10 |
| Generic ECS `10` systems private edit | 12 | **1** | **-91.7%** | 11 | 176 / 748 (23.5%) | 64 |
| Generic ECS `50` systems private edit | 53 | **1** | **-98.1%** | 52 | 816 / 3,468 (23.5%) | 304 |
| Generic ECS `100` systems private edit | 105 | **1** | **-99.0%** | 104 | 1,616 / 6,868 (23.5%) | 604 |

## Verification and release
- **Delta key verify mode (`p05-generics-partition`):** Verified 0 mismatches under `AGNI_INTERNAL_CGU_KEY_DELTA=verify` on 10-module generic private edit, full recompute on `--debug=lines` switch, safe MAC rejection + fallback on corrupted `cgu-key-delta.v1`, and full recompute under `AGNI_INTERNAL_CGU_KEY_DELTA=off`.
- **Single-flight concurrency, cycles & demand graph (`p05-generics-unit-tests`):** Verified 8-thread single-flight `SpecializationDedup` (`1` ComputeOwner, `7` ReusedReady), same-thread recursive `CycleDetected` without deadlock, `FinishFailure` waking all waiters with `Failed`; verified `DemandGraph` diamond alternate-path retention, unrooted Tarjan SCC cycle pruning, rooted-cycle preservation, and live `AGNI_INTERNAL_VERIFY_DEMAND_GRAPH=1` new-instance add/undo parity.
- **Drill 15 body-sharing safety (`p05-generics-unit-tests` + `p05-generics-partition`):** Verified provably unused type parameters collapse cleanly in `observe` mode under `--debug=none`, while `--debug=lines`, exported/public/async/unsafe/address-taken/reflection-observed functions and any used type parameter (even equal-size types) strictly decline sharing.
- **Determinism & `perf-gate`:** Verified `-j 1` vs `-j 4` identical exits & instance counts; `perf-gate` re-recorded cleanly (`windows-amd64` ONLY: `one-body` 21->1, `public` 21->3, zero other counter changes) and `perf-gate-tests` PASS.
- **Rollback switches:** `AGNI_INTERNAL_CGU_KEY_DELTA=off`, `AGNI_INTERNAL_GENERIC_BODY_SHARING=off` (default), `AGNI_INTERNAL_PARTITION_MEMO=off`.
- **Next dependency ready:** P06 (Dependency loading and snapshots).
