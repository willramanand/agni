# P07 — Lowering and LLVM IR Quality

> Status — implemented. Reviewed at `9d3ced812`.

- **Phase**: P07 (Lowering and LLVM IR quality)
- **Date**: 2026-12-26
- **Branch**: `agni_compiler_architecture`
- **Baseline**: Frozen P00 binary `build-p00-baseline/agni.exe` (`2ca65512e24cbc969f4aa1656b9e93223deea6b7`, SHA-256 `0C43E35FE1E16CBEE9082F18841AD31247875501BECEB6C73B449EEF672448D6`)
- **Host**: Windows 11 x64 (`AMD64`), i9-13900K (24C/32T), 63.7 GiB RAM, Clang/LLVM 23.1.1

## Deliverables

1. **Precomputed Per-Generation Lowering Query Index (P07.1)** (`src/partition/{QueryIndex.{hpp,cpp},Partition.hpp,CrossUnit.{hpp,cpp}}`, `src/lowering/Abi.cpp`, `src/driver/PartitionPlan.cpp`):
   - Built immutable `PartitionQueryIndex` once per finalized `Partition` (before parallel lowering, on both memo-hit and non-memo paths) using compact CSR edge arrays (`m_Edges`, `m_EdgeOffsets`), `m_LinkToId` keyed by stable `std::string_view` (zero global raw-pointer maps), and single-pass `m_InlineCalledLinks`.
   - Preserves **1:1 LIFO AST traversal parity** and exact `k_MaxVisitedInstances = 16` bounded root-query semantics (no cross-root transfer of partial exhausted walks), with identity check (`m_FunctionPtrs[id] == &f`) and legacy fallback for absent/unregistered bodies.
   - Zero atomic contention on hot normal builds (`m_CollectStats` enabled only when `AGNI_INTERNAL_TIMINGS_DETAIL=1`, opt-report, or `verify` is active).
   - Kill switch `AGNI_INTERNAL_QUERY_INDEX=off|verify|use` (default `use`).
2. **Shadow Structural Cross-Unit Cost Model (P07.2)** (`src/partition/CrossUnitCost.{hpp,cpp}`):
   - Disjoint single-pass AST scoring (`1` scalar op, `2` memory op, `3` branch, `5` direct call, `8` indirect call, `8` loop; `m_IncompleteBody` fallback) + separate benefit score.
   - Strictly **shadow-only** under `AGNI_INTERNAL_COST_MODEL=shadow|off` (default `off`) and opt-report inspection; never mutates `Partition`, cross-unit copy decisions, or CGU keys.
3. **Optimization Reporting, Remarks & Assembly Emission (P07.3)** (`src/backend/llvm/{llvm_api.inc,Emit.{hpp,cpp},OptReport.{hpp,cpp}}`, `src/driver/{FileRequest.{hpp,cpp},FileSession.cpp,NoopProbe.cpp,CacheState.cpp,WarmRecheck.cpp,EmitUnit.{hpp,cpp},EmitBatch.cpp}`, `src/Noop.{hpp,cpp}`):
   - Bound LLVM 23 C API `LLVMContextSetDiagnosticHandler`, `LLVMContextGetDiagnosticHandler`, `LLVMContextGetDiagnosticContext`, `LLVMGetDiagInfoDescription`, `LLVMGetDiagInfoSeverity` (D19 append-only).
   - Thread-safe per-`LLVMContextRef` RAII diagnostic guard captures real LLVM optimization remarks (`inline`, `loop-vectorize`, `slp-vectorizer`) at O2+ without leaking remarks to stderr or corrupting `--json` stdout; gracefully reports `"unavailable_at_o0"` at O0.
   - Clones `LLVMModuleRef` via `LLVMCloneModule` before `LLVMAssemblyFile` emit so `--emit-asm` never mutates `module` prior to object/bitcode emission; prevents multi-CGU collisions via `<stem>.cgu-<i>.s` + combined output.
   - Added `--optimization-report=<path>`, `--emit-asm=<path>`, `--explain-inlining`, `--explain-vectorization` (plus internal env overrides `AGNI_INTERNAL_OPT_REPORT`, `AGNI_INTERNAL_EMIT_ASM`, `AGNI_INTERNAL_EMIT_OPT_IR`, `AGNI_INTERNAL_EXPLAIN_INLINING`, `AGNI_INTERNAL_EXPLAIN_VECTORIZATION`), protected with `OutputGuard`, rejected with `--emit-obj`, and bypassing no-op/store/warm cache shortcuts so reports never omit CGUs.
   - Exposed `lowering_queries` and `cross_unit_cost` in `0.2-detail` JSON while keeping schema `"0.2"` `Counters` and `Timings::Json()` untouched.
4. **Tests & Wiring** (`cmake/CompilerTargets.cmake`, `cmake/tests/{Unit,Benchmarks}.cmake`, `docs/architecture/compiler-sources.csv`, `tests/partition/LoweringQueryTests.cpp`, `tests/test_p07_lowering_ir_quality.py`):
   - C++ unit tests (`p07-lowering-query-tests`): 15-, 16-, and 17-hop chains, non-transferability, cycles, inline-caller parity, `Off`/`Verify`/`Use` counters, disjoint structural weights, and opt-report JSON escaping.
   - Live E2E suite (`p07-lowering-ir-quality`): `verify`/`use`/`off` IR & executable parity, shadow cost model, real LLVM remarks & asm at O2, cached rebuild bypass, O0 graceful status, `--json` stdout isolation, and multi-CGU (`cgus_built > 1`) non-collision.

## Verification

- `python -I scripts/check_compiler_layers.py`: **PASS** (`1379 inputs, 43 owners, 8642 edges`)
- Release build (`./scripts/build.ps1 -Configuration Release -BuildDirectory build-release -SkipTests`): **PASS** (0 warnings, `-Werror`)
- CTests: **7/7 PASS** (`p07-lowering-query-tests`, `llvm-emission`, `llvm-smoke`, `perf-gate` EXACT MATCH, `p05-generics-partition`, `p06-dep-snapshots`, `p07-lowering-ir-quality`), plus `tests/test_timings_detail.py` **5/5 PASS**.

## Live Paired Benchmark (12-Deep Closure-Chain Multi-Unit O2 Fixture, 3,209 Functions, 137 CGUs)

Interleaved 6-round A/B/C (`build-p00-baseline/agni.exe` vs `build-release/agni.exe` `QUERY_INDEX=off` vs `QUERY_INDEX=use`, `--opt-level=2 --debug=none --no-daemon --no-incremental`):

| Metric | Frozen P00 | Candidate (`off`) | Candidate (`use`) | `use` vs `off` | `use` vs P00 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `llvm_ir` lowering ms (median) | `524.75` | `566.78` | **`398.98`** | **`-29.61%`** | **`-23.97%`** |
| `wall_ms` (median) | `889.95` | `863.40` | `868.17` | `+0.55%` | `-2.45%` |
| `total_ms` (median) | `822.00` | `794.33` | `804.23` | `+1.25%` | `-2.16%` |
| `partition_ms` (median) | `100.69` | `107.30` | `108.21` | `+0.85%` | `+7.47%` |

- **Query elimination**: `26,368 / 26,368` (**100%**) repeated `IsClosureSpecialized` AST walks eliminated; index built in **`3.45 ms`** (`3,209` functions, `3,072` edges); `AGNI_INTERNAL_QUERY_INDEX=verify` **PASS** (0 mismatches; identical exit code `64`).
- **Shadow cost model**: `3,209` functions evaluated in `4.66 ms` (`avg_score = 12`), zero mutation of CGUs or keys.
- **Optimization report**: `agni-opt-report 1` captured **`3,347` Agni decisions**, **`20,746` real LLVM 23 optimization remarks** (`llvm_remarks_available: true`), and **137** collision-free per-CGU `.s` files + combined `out.s`.
- **Not verified live**: Project-mode CLI pass-through (`agni build --manifest-path ... --optimization-report`) and `capabilities --format json` documentation update (prototype wired at file-driver level per P07.3 "Prototype internally first").
