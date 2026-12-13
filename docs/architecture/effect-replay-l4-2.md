# L4.2 Summary Effect Logging and Replay Design

> Status — implemented. Reviewed at `e8594406c`.

## Problem

Under module summaries v3 (`crux-summary-3`), checking any plain function body that increments `program.body_effects` via `record_body_effect` (`src/checker.cpp:176-181`, `26461-26474`) marks the entire unit `tainted` (`summaries->tainted[current] = 1`). Once tainted, `collect_summaries` (`src/summary.cpp:762`) refuses to store any summary for that unit, forcing every subsequent edit in a package to re-parse and re-check every plain function in every tainted module (on large workspaces such as `vortex-crux`, tainting nearly all units and keeping borrow work near cold cost).

## Design Overview (Summary v4 + Effect Replay)

Replace binary whole-unit tainting for deterministic, content-keyed compiler effects with an ordered **effect log** per summarized unit (`fx` records in `crux-summary-4`), replayed deterministically inside `BodySummaries::take_summary` (`src/summary.cpp:593`).

### 1. Replacing `++program.body_effects` with Structured Effect Records

Every `record_body_effect(program, SummaryEffect::...)` site in `src/checker.cpp` emits a canonical, content-addressed `RecordedEffect` entry when recording (`!summaries->skips(current)` and checking a `summary_plain_function` body):

| Existing Site (`src/checker.cpp`) | `SummaryEffect` Kind | Replay Action / Canonical Key |
|---|---|---|
| `src/checker.cpp:5464` | `TypeInstance` | Recreate / ensure struct/enum generic instantiation from `(module_key, decl_name, type_arg_keys)` |
| `src/checker.cpp:5828` | `Tuple` | Ensure tuple structure entry from sorted/ordered element `TypeKey` list |
| `src/checker.cpp:6442` | `ResultShape` | Ensure `Result<T, E>` enum shape from `(ok_type_key, err_type_key)` |
| `src/checker.cpp:12697` | `DynamicCall` | Register dynamic dispatch / vtable requirement from `(interface_key, concrete_type_key, method_name)` |
| `src/checker.cpp:13390` | `GenericCall` | Recreate generic function instance from `(callee_link_name, type_arg_keys)` |
| `src/checker.cpp:15321` | `Closure` | Reconstruct closure environment layout/type from canonical capture descriptor & body key |
| `src/checker.cpp:19743` | `AsyncOperation` | Ensure async frame / operation struct from `(fn_link_name, type_arg_keys)` |
| `src/checker.cpp:19971` | `AsyncPoll` | Record / register async poll helper from canonical async operation key |
| `src/checker.cpp:20012` | `OperationPoll` | Record operation poll state from canonical async operation key |
| `src/checker.cpp:20589` | `WriteInstance` | Ensure write-side generic / format instance from canonical callee & arg keys |

Rules for recording vs tainting:
- **Content-keyed only**: Keys never encode unit ordinals, `Source*` pointers, or AST node addresses; every key resolves across units purely by canonical module path, link name, and `TypeKey`.
- **Non-replayable effects keep unit tainted**: `SummaryEffect::Diagnostic` (`src/checker.cpp:26467`), `SummaryEffect::BorrowDiagnostic`, and fallback `SummaryEffect::Registry` (`26470`, where `body_effect_mark` changed without a structured `record_body_effect` entry) still mark `tainted[current] = 1` so tainted/diagnostic units are never skipped.
- **No speculative leakage**: `check` transactional rollback (`src/checker.cpp:35936`, `36118`) saves and truncates the active function's `RecordedEffect` buffer alongside `program.body_effects`.

### 2. Wire Format (`crux-summary-4`) and Bounds (`src/summary.hpp`, `src/summary.cpp`)

Bump the summary file header and MAC domain tag (`src/summary.cpp:17`):
- Header: `"crux-summary-4\n"`
- MAC domain tag: `"crux-summary-mac-4\n"`
- Each `unit <predict> <input> <source> <fn_count>\n` section emits `fn` lines, `dep` lines, followed by deterministic deduplicated-in-order `fx` lines:
  ```text
  fx <kind> <payload_bytes>:<payload>
  ```
- Bounded parsing in `parse_summaries`: enforce per-unit effect cap (`summary_effect_limit`, proportional to `summary_function_limit`), strict `<kind>` validation against known replayable tags, non-nested flat payload tokens, and constant-time keyed BLAKE3 MAC verification before parsing any line. Any malformed, truncated, or unverified `fx` record discards the entire summary file cleanly (`std::nullopt`).

### 3. Deterministic Replay in `BodySummaries::take_summary`

When `take_summary(Program& program, size_t index)` (`src/summary.cpp:593`) accepts a candidate summary for unit `index`:
1. Verify function table, `deps`, and MAC-authenticated `UnitSummary` preconditions as in v3.
2. Replay each `RecordedEffect` in `candidate->effects` through the **exact same idempotent checker/program helpers** used on cold runs (creating `structure_instances`, `enumeration_instances`, `tuple_structures`, `result_shapes`, `closure_environments`, `async_polls`, etc., in recorded order).
3. Wrap replay with an active `ReplayGuard`:
   - If any referenced target module, declaration, interface, or `TypeKey` cannot be resolved cleanly or violates bounds/invariants, immediately **abort unit summary application and throw `SummaryStale`** (`src/summary.hpp:108`) rather than partially mutating `Program`.
4. Ensure `apply_summary_bits` (`src/summary.cpp:680`) and downstream lowering see identical registries and instance tables whether unit `index` ran cold or skipped via summary.

### 4. Tamper Resistance and `--verify-incremental` Assertion

- **Tamper / Corruption -> `SummaryStale`**:
  - Mutating bytes inside any `fx` line or MAC invalidates the keyed BLAKE3 MAC -> `parse_summaries` returns `std::nullopt` (falls back to cold parse, zero skipped units).
  - Tampering with on-disk source vs cached input digests, omitting required `fx` entries, or producing divergent `unit_input_digest` (`src/main.cpp:2718-2739`) triggers `throw SummaryStale{}`, restarting compilation cleanly in `src/main.cpp:5073` / `5313` / `5441` with `summaries->read = false`.
- **`--verify-incremental` (`CRUX_INTERNAL_VERIFY_INCREMENTAL` / `body_effect_mark`)**:
  - `body_effect_mark(program, source)` (`src/checker.cpp:186`) stays active as an invariant check: under `--verify-incremental`, `src/main.cpp:5430-5433` compiles both the incremental/summarized build and a fresh cold shadow build, comparing resulting object files and final executable byte-for-byte.
  - Inside `checker.cpp`, `body_effect_mark` validates that every plain body's mutation of program registries matches either the logged `RecordedEffect` stream or sets `SummaryEffect::Registry` (preventing unlogged side effects from silently skipping in future edits).

## Exact File Ownership Map (for L4.2 Implementation)

| File | Responsibility |
|---|---|
| `src/summary.hpp`, `src/summary.cpp` | `crux-summary-4` format/MAC, `RecordedEffect` structs, bounded `fx` serialize/parse, `UnitSummary::effects` |
| `src/checker.cpp` | Capture canonical `RecordedEffect` payloads at all 10 `record_body_effect` sites; roll back effect log on unwind; replay helper invocation from `BodySummaries` |
| `src/main.cpp` | Wire effect replay callback / handle `SummaryStale` retry (`5073`, `5313`) cleanly |
| `src/build_cache.cpp` | Include replayed instances cleanly in `unit_input_digest` (`369`) |
| `tests/test_l4_2_effect_replay.py`, `CMakeLists.txt` | Verify unit skips with effects (`units_tainted` drop), `--verify-incremental` parity, and tampered `fx` line -> `SummaryStale` recovery |

## Verification Plan (for L4.2 Implementation)

1. Confirm tainted units/functions drop sharply on generic/closure/`Result`-heavy packages (`tests/test_l4_2_effect_replay.py`, plus `vortex-crux` benchmark `--explain` summary report).
2. Run `--verify-incremental` across cold vs summarized warm builds (exact object & executable equality).
3. Corrupt/omit/reorder `fx` records in unit tests and assert `SummaryStale` fallback produces identical final output.
