# L5.2 — Export Index

> Status — implemented. Reviewed at `7f4c1bb96`.

The [export walk](../../src/modules/Exports.cpp) follows re-exports. The [session](../../src/driver/ModuleSnapshots.cpp) verifies recorded hops before reuse. Links to retired files below refer to the reviewed revision.

`Loader` in [the module loader](https://github.com/willramanand/agni/blob/7f4c1bb964e16b89142ba09942e11f6dd650d9d3/src/modules.cpp) and [the stdlib snapshot](https://github.com/willramanand/agni/blob/7f4c1bb964e16b89142ba09942e11f6dd650d9d3/src/std_snapshot.cpp) resolve single-symbol `pub import` re-export chains through a bounded export index instead of loading and checking the full transitive closure of intermediate facades or mixed modules. This implements L5.2 in [the language simplification roadmap](language-simplification-roadmap.md).

## Mechanism

1. **Lazy cold export-route resolution (`src/modules.cpp`).**
   - In `Loader::follow`, when a non-std unit imports a symbol `m::Item` whose parent module `m` is not yet loaded in `program.units`, `resolve_export_route` inspects `ExportSummary` (`peek_export_summary`) across up to `32` `pub import` hops (`own_decls`, `pub_reexports`, `non_pub_imports`, `@target`-filtered via `select_target`).
   - When the chain terminates at a defining module `def` that declares `Item` (without passing through non-`pub` imports, `pub(pkg)` items, or `pub import whole_module` errors), `Loader::follow` calls `load()` directly on `def` and binds `unit.imported_symbols` and `unit.symbol_paths["m.Item"]` directly to `def::Item`. Intermediate modules (`std::sql`, `std::sql::types`) are never added to `program.units` or `program.order`.
   - Any error condition (missing file, parse error, module identity mismatch `E0112`, cycle `E0901`, private/non-exported symbol `E0110`/`E0111`, conflicting `E0113`, illegal whole-module `pub import`) falls back to the normal `load()` + `visit()` path so all existing diagnostics and spans stay unchanged.
   - `unit.shipped_std` files bypass this shortcut (already leaf-clean under L5.1a) so `--lint` `W0922` still detects forbidden facade imports inside `stdlib/std/`.
2. **Filtered speculative prefetch (`Loader::prefetch`).**
   - `prefetch()` distinguishes whole-module candidates (`full_wanted`) from symbol-filtered candidates (`symbol_wanted`). Intermediate re-exporting files enqueue only the target `pub import` branch for the requested symbol name instead of fan-out prefetching unrelated siblings (`sqlite`, `pg`, `mysql`, `mssql`, `pool`, etc.).
3. **MAC-verified stdlib snapshot integration (`src/std_snapshot.{hpp,cpp}`).**
   - Snapshot format bumped to `std_snapshot_version = 18` with bounded `StdSnapshotExportRoute` / `StdSnapshotExportHop` records (`std_snapshot_max_export_routes = 16384`, `std_snapshot_max_export_hops = 32`), covered by both `compute_manifest_digest` and the full-payload BLAKE3 MAC.
   - `parse_std_snapshot` bounds-checks counts before reserving, validates non-empty tokens, clean relative paths, sorted unique `(from_module, symbol_name)` keys, and live `target_module` membership.
   - On warm lookup in both `prefetch()` and `resolve_export_route()`, every intermediate hop file is freshness-verified on disk via `verify_std_snapshot_file_fresh` (2s racily-clean stat window or BLAKE3 digest) and rejected atomically (`any_stale_on_disk = true`) if edited, missing, or overlayed.

## Coherence & Safety

Agni forbids defining inherent methods outside a type's defining module (`E0100`) and enforces strict orphan coherence on trait conformances (`E0415`). Bypassing pure re-export hops therefore cannot drop any visible method or trait impl on the imported type, and two aliases reaching the same type via different re-export paths resolve to the same nominal unit and item.

## Measured Results

Measured cold with `agnic check --no-incremental --no-daemon --timings` and warm with `AGNI_STD_SNAPSHOT=on`:

- `import std::uuid::Uuid;`: **`25`** `modules_checked`
- `import std::sql::Uuid;` (`sqluuid`): **`119` -> `25`** `modules_checked` (`<= uuid + 2` met)
- `import std::sql::types::Uuid;`: **`29` -> `25`** `modules_checked`
- `import std::sql;` (whole facade): **`119`** `modules_checked` (unchanged)
- Warm `sqluuid` build: **`std_snapshot_hit = 1`**, **`modules_checked = 1`**, **`std_bodies_checked = 0`**

Verified in [the L5.2 export-index test suite](../../tests/integration/test_modules_and_stdlib.py).
