# L6.4 Gate Stability and Schema Hardening

> Status — implemented. Reviewed at `b12f55e10`.

## Summary

Stabilizes incremental LSP counter tracking, versions the perf-gate counter schema, refreshes the `windows-amd64` baseline, registers `l1-4-emit-deps` in CTest, and records 20 consecutive clean stability runs.

## Fixes

1. **LSP Version & Generation Tracking**
   - Added `uint64_t generation = 0` to `Analysis` (`src/lsp/documents.hpp`) and `superseded_analyses` to `Server::Stats` (`src/lsp/server.hpp`, `src/lsp/server.cpp`).
   - Moved `finished_analyses`, `incremental_analyses`, `units_rechecked`, `fallbacks`, and `interned_type_name_bytes` accounting in `Server::collect()` (`src/lsp/documents.cpp`) past the `found->second.generation != flight->generation` guard so completed-but-superseded analyses still preserve D241 reusable bases without inflating incremental recheck counters.
   - Required `analysis->generation == document.generation` in `Server::current()` (`src/lsp/documents.cpp`) and `Server::publish()` (`src/lsp/diagnostics.cpp`), and exposed top-level `document_version` and `generation` in `clynx/dumpAnalysis` (`crux/dumpAnalysis`).
   - Updated `tests/test_lsp_incremental.py` to assert `document_version`, `state.version`, monotonic `generation`, rapid `didChange` burst isolation, and same-version configuration invalidation (`run_version_generation_isolation`).

2. **Perf Counter Schema Versioning**
   - Updated `scripts/perf_gate.py` and `benchmarks/perf-gate/expected.json` to `SCHEMA = "clynx-perf-gate/2"` with explicit `COUNTER_SCHEMA_VERSION = "0.2"`, complete `SCENARIOS = ["cold", "noop", "one-body", "public"]`, and strict integer/keyset/metadata validation (`validate_counter_map`, `validate_expected`) plus `clynx`/`clynxc` binary resolution (`compiler_binary`).
   - Re-recorded the `windows-amd64` baseline in `benchmarks/perf-gate/expected.json` and expanded `tests/test_perf_gate.py` (`test_counter_schema_validation`, `test_corrupt_expected_is_a_setup_error`) to cover schema mismatches, counter type errors, and malformed manifests.

3. **CTest Registration**
   - Registered `l1-4-emit-deps` (`tests/test_l1_4_emit_deps.py`) in `CMakeLists.txt` (`LABELS fast TIMEOUT 180`).

## 20-Consecutive-Run Stability Log

Each cycle executed in sequence on `build-release` (`task-1499`, `windows-amd64`):
- `ctest --test-dir build-release -R "^lsp-incremental$" --output-on-failure`
- `python -I tests/test_perf_gate.py build-release/clynx.exe build-release/schema-streak-work Verdict`
- `ctest --test-dir build-release -R "^perf-gate$" --output-on-failure`
- `ctest --test-dir build-release -R "^doc-links$" --output-on-failure`

| Run | Result | Duration | Run | Result | Duration |
| --- | --- | --- | --- | --- | --- |
| 1/20 | PASS | 9.49s | 11/20 | PASS | 7.46s |
| 2/20 | PASS | 7.76s | 12/20 | PASS | 8.26s |
| 3/20 | PASS | 8.46s | 13/20 | PASS | 8.13s |
| 4/20 | PASS | 8.29s | 14/20 | PASS | 7.55s |
| 5/20 | PASS | 8.93s | 15/20 | PASS | 7.31s |
| 6/20 | PASS | 8.22s | 16/20 | PASS | 7.11s |
| 7/20 | PASS | 7.95s | 17/20 | PASS | 6.97s |
| 8/20 | PASS | 7.96s | 18/20 | PASS | 6.94s |
| 9/20 | PASS | 7.97s | 19/20 | PASS | 7.02s |
| 10/20 | PASS | 7.13s | 20/20 | PASS | 8.01s |

Streak result: `20/20 PASS`.

## Verification Suite

`ctest` suite on `build-release`:
- `doc-links`, `doc-rationale`, `lsp-0`, `lsp-1`, `lsp-2`, `lsp-3`, `lsp-incremental`, `l1-4-emit-deps`, `perf-gate`, `perf-gate-tests`: `10/10 PASS`.

## F25 Follow-up: Host-Independent `parallel_body_workers` & Refreshed HEAD Streak (`3cedff4a3`)

- Excluded host-core-dependent `parallel_body_workers` from exact counter comparison (`IGNORED_COMPARE_COUNTERS` in `scripts/perf_gate.py`) while keeping full 48-key schema validation (`validate_counter_map`).
- Added unit coverage in `tests/test_perf_gate.py` (`Verdict.test_compare_exact`) confirming `parallel_body_workers` variance passes while `parallel_body_tasks` drift fails.
- Re-recorded `windows-amd64` baseline in `benchmarks/perf-gate/expected.json` at `3cedff4a3` and verified a `20/20 PASS` consecutive streak via `ctest --test-dir build-release -C Release -R "^perf-gate$" --output-on-failure`:

| Run | Result | Duration | Run | Result | Duration |
| --- | --- | --- | --- | --- | --- |
| 1/20 | PASS | 2.20s | 11/20 | PASS | 1.58s |
| 2/20 | PASS | 2.39s | 12/20 | PASS | 2.56s |
| 3/20 | PASS | 2.09s | 13/20 | PASS | 1.84s |
| 4/20 | PASS | 2.98s | 14/20 | PASS | 2.30s |
| 5/20 | PASS | 1.51s | 15/20 | PASS | 1.86s |
| 6/20 | PASS | 3.85s | 16/20 | PASS | 2.21s |
| 7/20 | PASS | 1.77s | 17/20 | PASS | 1.58s |
| 8/20 | PASS | 1.56s | 18/20 | PASS | 2.90s |
| 9/20 | PASS | 2.15s | 19/20 | PASS | 2.39s |
| 10/20 | PASS | 2.43s | 20/20 | PASS | 2.05s |

Streak result: `20/20 PASS`.
