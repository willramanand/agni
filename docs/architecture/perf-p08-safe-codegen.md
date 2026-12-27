# P08 — Safe Generated-Code Optimization

> Status — implemented. Reviewed at `28b11ef9a`.

- **Phase**: P08 (Safe generated-code optimization)
- **Date**: 2026-12-26
- **Branch**: `agni_compiler_architecture`
- **Baseline**: Frozen P00 binary `build-p00-baseline/agni.exe` (`2ca65512e24cbc969f4aa1656b9e93223deea6b7`, SHA-256 `0C43E35FE1E16CBEE9082F18841AD31247875501BECEB6C73B449EEF672448D6`)
- **Host**: Windows 11 x64 (`AMD64`), i9-13900K (24C/32T), 63.7 GiB RAM, Clang/LLVM 23.1.1

## Deliverables

Three independently verified, kill-switchable, layer-pure safe IR/lowering optimizations (default ON at optimizing levels `--opt-level >= 1` / `--release`, default OFF at O0 so dev/perf-gate IR remains 100% byte-identical):

1. **Dominating Bounds-Check Elimination & Guarded Fast Loop (`AGNI_INTERNAL_OPT_BOUNDS=on|off`)** (`src/lowering/{LoopProof.{hpp,cpp},Statements.cpp,Expressions.cpp}`):
   - Proves `0 <= i < bound` for canonical non-escaping `usize` `for` loops (`i < a.len()`, `i < N`, or invariant `n`) where `i` and container headers are neither mutated, `&mut`/`&raw`-escaped, nor declared inside the loop body (pre-loop `RawAddress` and `Subslice` escapes rejected conservatively).
   - Eliminates `P0006` bounds guards on primary proven containers while keeping `getelementptr inbounds`.
   - For multi-slice loops (`dst[i] = a[i] +% b[i]`), emits a pre-loop `len(s) >= bound` runtime guard branching to a panic-free fast loop (enabling LLVM `loop-vectorize` / SIMD `vpaddd`/`paddd`) vs the **exact original checked fallback loop** when any secondary slice is shorter — preserving all preceding stores and exact `P0006` panic location (Drill 14).
2. **NRVO, Direct-In-Place Assignment & Immutable Indirect ABI Zero-Copy (`AGNI_INTERNAL_OPT_AGGREGATE=on|off`)** (`src/lowering/{AggregateProof.{hpp,cpp},Abi.cpp,Definitions.cpp,Statements.cpp}`):
   - **NRVO**: Allocates a proven single-return local directly in `%sret` (`m_ResultSlot`) when `!NeedsCleanup()`, no `Defer`, no `Expr::Kind::Try` overlap, no `m_PartialMoves`, and non-escaping; eliminates redundant return `Into` copy and stack `alloca`.
   - **Direct-in-place assign**: Constructs non-aliasing RHS directly into target variable without `Scratch` + `Transfer` memcpy; rejects self-referential swaps (`p = Pair { a: p.b, b: p.a }`) and escaping targets.
   - **Indirect ABI attributes & zero-copy call args**: Emits LangRef-sound `noalias`, `readonly`, `captures(none)` on immutable non-escaping native `Passing::Indirect` parameters (matching `BeginFunction` gates, excluding synthetic dynamic/pointer call shapes), and passes provably immutable non-escaping locals (`IsImmutableLocalInFunction`) directly without per-call `Scratch` copies (with empty `Arg::m_Slot` so `CallValue` never releases local storage).
3. **Checked Loop Induction Non-Overflow Proof (`AGNI_INTERNAL_OPT_INDUCTION=on|off`)** (`src/lowering/{LoopProof.{hpp,cpp},Statements.cpp,NumericOperations.cpp}`):
   - Proves `i += 1` cannot overflow when loop condition is strict `i < bound` of the same integer type and `i` is unmodified/non-escaping in the loop body (strictly rejects `<=`, so `u8 <= 255` retains `P0001`).
   - Emits plain `add` in the loop latch without `P0001` overflow panic, unblocking LLVM SCEV and loop vectorization.
4. **Driver Options, Cache Isolation & Tracing** (`src/lowering/api/Options.hpp`, `src/lowering/SafeOptConfig.hpp`, `src/lowering/ModuleEmission.cpp`, `src/driver/{EmitBatch.cpp,ObjectBuild.cpp,BuildIdentity.cpp}`):
   - Propagated `LoweringOptions::m_Optimize` + per-opt toggles (`AGNI_INTERNAL_OPT_BOUNDS`, `AGNI_INTERNAL_OPT_AGGREGATE`, `AGNI_INTERNAL_OPT_INDUCTION`, `AGNI_INTERNAL_OPT_TRACE=1`) while keeping `lowering` layer pure (no `platform` includes).
   - Appended active P08 kill switches to `BuildIdentity` toolchain fingerprint so toggling any switch never hits stale CGU objects or no-op manifests.

## Verification

- `python -I scripts/check_compiler_layers.py`: **PASS** (`1384 inputs, 43 owners, 8657 edges`)
- Release build (`./scripts/build.ps1 -Configuration Release -BuildDirectory build-release -SkipTests`): **PASS** (0 warnings, `-Werror`)
- CTests: **4/4 PASS** (`llvm-emission`, `perf-gate` EXACT MATCH, `p07-lowering-ir-quality`, `p08-safe-codegen-opt` 6/6 tests including `AGNI_INTERNAL_SINK_CHECK=1`, Tarjan panic-free loop cycle + `add_slices` SIMD `vpaddd`/`paddd` verification, boundary lengths `0,1,3,4,5,7,8,9,15,16,17,64` + unaligned subslice, Drill 14 short-slice panic order, self-referential swap, early-return NRVO rejection, NaN/`±0`/`±Inf`, `u8 <= 255` `P0001`, and per-function kill-switch independence + cache isolation).

## Live Pinned CPU 0 Runtime Benchmarks (`--release`, 15 Interleaved Samples vs Frozen P00)

Multi-module `--release` workloads (dynamic slice lengths + cross-CGU calls, pinned to CPU 0):

| Workload | Frozen P00 med (ms) | Candidate P08 med (ms) | Paired Ratio | Delta |
| --- | ---: | ---: | ---: | ---: |
| `cross_unit_bigstruct_nrvo` (64B struct NRVO + direct assign) | `428.44` | **`184.64`** | **`0.4322`** | **`-56.90%`** |
| `cross_unit_array256_zerocopy` (256B immutable `Indirect` param) | `169.93` | **`78.33`** | **`0.4584`** | **`-53.91%`** |
| `dyn_slice_axpy_f64` (3-slice dynamic `f64` AXPY) | `42.57` | **`40.81`** | **`0.9667`** | **`-4.15%`** |
| `dyn_slice_saxpy_i32` (4-slice dynamic `i32` SAXPY) | `39.13` | **`38.79`** | **`0.9675`** | **`-0.89%`** (`-3.25%` paired) |
| `dyn_slice_sum_u32` (dynamic `u32` slice sum) | `42.86` | **`42.18`** | **`0.9836`** | **`-1.60%`** |
| **5-kernel suite geometric mean** | — | — | **`0.7115`** | **`-28.85%`** |

Additional 10-pair 5-slice heavy dynamic SAXPY (`2M` reps, minimal startup dilution): `256.07 -> 247.57 ms` (`-3.32%`).
Single-unit baseline parity (`slice_saxpy_vec`, `slice_sum_bounds`, `array_param_64`, `struct_step_nrvo`, `checked_induction_u32`): geomean `0.9935` (`-0.65%`, zero regressions).

- **Not verified live**: External downstream Grain/Spindle library suites (not present in this repository); non-x86-64 (AArch64/RISC-V) native execution.
