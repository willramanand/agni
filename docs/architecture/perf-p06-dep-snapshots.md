# P06 — Dependency Loading and Snapshots

> Status — implemented. Reviewed at `117b4d815`.

- **Phase**: P06 (Dependency loading and snapshots)
- **Date**: 2026-12-26
- **Branch**: `agni_compiler_architecture`
- **Baseline**: Frozen P00 binary `build-p00-baseline/agni.exe` (`2ca65512e24cbc969f4aa1656b9e93223deea6b7`, SHA-256 `0C43E35FE1E16CBEE9082F18841AD31247875501BECEB6C73B449EEF672448D6`)
- **Host**: Windows 11 x64 (`AMD64`), i9-13900K (24C/32T), 63.7 GiB RAM, Clang/LLVM 23.1.1

## Deliverables

1. **Snapshot Telemetry & DAG Index** (`src/cache/snapshot/SnapshotTelemetry.hpp`, `src/cache/snapshot/PackageDag.{hpp,cpp}`):
   - Single-pass `PackageUnitIndex` replacing `O(P * U)` unit scans across `SnapshotPlan`, `Hydrate`, and `ModuleLoad`.
   - Deterministic level-ordered `ResolvedPackageDag` built once per request (eliminating repeated `weakly_canonical` and per-package topological walks).
   - Detailed `0.2-detail` `"snapshots"` telemetry (`attempted_units`, `consumed_units`, `source_bytes`, `bytes_decoded`, `replace_bit_ast_decodes_avoided`, `dag_packages`, `dag_levels`, `physical_validations_reused`, `lookup_ms`, `hydrate_ms`, `fallback_ms`, `serialize_ms`, `reparse_ms`, and exact outcome counts) while leaving schema `"0.2"` `Timings::Json()` untouched.
2. **O(1) Replace-Bit Header Flags & Shared Physical Input Validation** (`src/cache/snapshot/{Format.hpp,PackageStore.{hpp,cpp},Hydrate.cpp}`):
   - Stored `k_PkgSnapshotFlagReplaceBitKnown` (`1u << 0`) and `k_PkgSnapshotFlagHasReplaceBit` (`1u << 1`) in MAC-covered `.agnipkgmod` header flags while keeping `k_PkgSnapshotVersion == 11` (and `flags == 0` default for backward/downgrade compatibility; unknown bits and orphan `HasReplaceBit` rejected with `DeserializationError`).
   - Eliminated full per-unit AST decoding (`BundleHasReplaceBit`) on every warm `.agnipkgmod` hit; legacy `flags == 0` snapshots fall back cleanly to `BundleHasReplaceBit`.
   - Detailed `PackageSnapshotReadStatus` classification (`Absent`, `IoError`, `DeserializationError`, `MacMismatch`, `ContextMismatch`, `Ok`) with MAC verification strictly preceding inner context checks.
   - Normalized full-path shared physical validation cache across `m_StdInputs` and `m_FacadeInputs` in `PackageInputsFresh`.
3. **Driver & P03/P06 Seam Fix** (`src/driver/{SnapshotPlan.{hpp,cpp},ModuleLoad.cpp,FileCheck.cpp}`, `src/Noop.{hpp,cpp}`, `src/cache/FnReusePlan.cpp`):
   - Wired O(1) replace-bit fast path, `ResolvedPackageDag`, `PackageUnitIndex`, reclaim-failure telemetry, and accurate `m_ConsumedUnits` reset on fallback/reload.
   - Live benchmark uncovered a +105 ms P03/P06 seam regression: `PlanFunctionReuse` / `CollectFunctionSummaries` was running `O(U^2)` upstream hashing and serializing all hydrated dependency units (`Unit::m_SnapshotHydrated == true`). Fixed by skipping hydrated units in `BuildCalleeIndex`, `BuildIdCounts`, `PlanFunctionReuse`, and `CollectFunctionSummaries` while hashing hydrated `m_ReplacesParameters` and `m_InferredReceiverView` inside `ComputeUnitDeclSurfaceDigest` so downstream user functions remain 100% sound.
4. **Tests & Wiring** (`cmake/CompilerTargets.cmake`, `cmake/tests/{Unit,Benchmarks}.cmake`, `docs/architecture/compiler-sources.csv`, `tests/cache/PackageDagTests.cpp`, `tests/test_p06_dep_snapshots.py`, `tests/test_l4_9_pkg_snapshot.py`):
   - Added unit test suite `p06-snapshot-dag-tests` (DAG topology, `PackageUnitIndex`, replace-bit header flags, unknown-flag/orphan/version/MAC rejection, shared physical validation reuse).
   - Added live E2E test suite `p06-dep-snapshots` (diamond/chain/star graphs, O0 & `--release` oracle parity, O(1) replace-bit decode avoidance, stale transitive edits, bitflip & truncated `.agnipkgmod` self-heal recovery, warning-package suppression, independent `AGNI_PKG_SNAPSHOT` / `AGNI_STD_SNAPSHOT` kill switches, schema `"0.2"` stability).

## Verification

- `python -I scripts/check_compiler_layers.py`: **PASS** (`1373 inputs, 43 owners, 8619 edges`)
- Release build (`./scripts/build.ps1 -Configuration Release -BuildDirectory build-release -SkipTests`): **PASS** (0 warnings, `-Werror`)
- CTest suite: **12/12 PASS** (`snapshot-format`, `p06-snapshot-dag-tests`, `l5-3-decl-only-std`, `l4-9-pkg-snapshot`, `perf-gate`, `perf-gate-tests`, `perf-daemon-warm`, `p02-incremental-check`, `p03-fn-reuse`, `p04-daemon-budgets`, `p05-generics-partition`, `p06-dep-snapshots`), plus `fn-reuse-plan-tests` PASS and `tests/test_timings_detail.py` **5/5 PASS**.

## Live Paired Benchmark (12-Package Layered Diamond/Star DAG, 156 Dep Units, 46,624 LOC)

Interleaved A/B (`build-release/agni.exe` vs frozen `build-p00-baseline/agni.exe`, `--no-daemon`, warm snapshot edit to `app/src/main.agni`, 12/12 package snapshot hits, 156 hydrated units, `replace_bit_ast_decodes_avoided = 12`):

| Workload | Pairs | `pkg_snapshot_ms` (P00 -> P06) | `load_modules_ms` (P00 -> P06) | `total_ms` (P00 -> P06) | `wall_ms` (P00 -> P06) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Warm `check` (default, P02+P03+P06) | 10 | `67.04 -> 18.62` (**`-72.2%`**, ratio `0.2950`) | `110.65 -> 63.69` (**`-42.4%`**, ratio `0.6274`) | `231.11 -> 224.64` (`-2.8%`) | `295.08 -> 282.20` (`-4.4%`) |
| Warm `check` (`CHECK_CACHE=off`) | 10 | `66.43 -> 24.34` (**`-63.4%`**, ratio `0.4022`) | `109.36 -> 68.74` (**`-37.1%`**, ratio `0.6588`) | `212.50 -> 194.70` (**`-8.4%`**) | `264.61 -> 248.41` (**`-6.1%`**) |
| Warm `build` (O0, `--debug=none`) | 8 | `86.25 -> 33.68` (**`-61.0%`**, ratio `0.3616`) | `146.03 -> 84.27` (**`-42.3%`**, ratio `0.6351`) | `578.06 -> 545.01` (**`-5.7%`**, paired ratio `0.9067`) | `636.91 -> 597.90` (**`-6.1%`**, paired ratio `0.9130`) |

- **Snapshot decode savings**: `replace_bit_ast_decodes_avoided = 12/12` (100% of package snapshots skipped full AST decode), `bytes_decoded = 7,950,709`, `hydrate_ms = 0.87–1.56 ms`, `lookup_ms = 8.95–16.87 ms`.
- **P03/P06 seam win**: Skipping `m_SnapshotHydrated` units in `FnReusePlan` recovered **~105 ms** on warm 46k-line multi-package `check` (`297.56 -> 191.95 ms` isolated).
- **Not verified live**: External/remote registry package fetch over network (tests ran `--offline` with local path dependencies).
