# L4.2b: Partition and Instance Placement Memo

> Status — implemented. Reviewed at `a6b621128`.

A private-body edit in a clean-summary module changes only that module's private bodies, leaving public interfaces, generic definitions, reachability edges, and monomorphized instance placement intact. Without partition memoization (`L4.2b`), `clynxc` still runs whole-program generic reachability expansion, instantiates every reachable generic body from scratch, and re-assigns every CGU.

`L4.2b` caches the partition and placement result (`.pmem`) keyed by the compiler/target/optimization slot and each unit's placement digest (masked provider context plus canonical unit effect multiset).

## Cache Key Composition

A `.pmem` record is stored at `<dir>/<slot_key>.pmem`, where `<dir>` is `CLYNX_PARTITION_CACHE` or `<cache_secret_dir>/partition-memo` (`CRUX_INTERNAL_PARTITION_MEMO=off|0|false`, `--no-incremental`, `--emit-whole-program`, and `--verify-incremental` forced instance rechecks bypass reuse).

1. **Slot key (`compute_partition_slot_key`)**: Keyed BLAKE3 over `partition_compiler_fingerprint` (the compiler identity header from `body_summaries->context`, or exe `FileStat` fallback), target/LLVM identity inputs, optimization level, `O2Cgus` mode, reachability options, and ordered module unit names (`partition-slot-v1`).
2. **Per-unit placement digest (`unit_placement_digest`)**:
   - **Fast shortcut**: When `program.body_summaries` skipped a unit (`skips(u)`) and its current `unit_inputs[u]` equals the candidate memo's recorded input digest, the candidate's stored `unit_placements[u]` digest is reused directly without walking its bodies or re-computing its effect multiset. Note that `std.cxmod`-hydrated units have `skips(u) == false`, so they fall through to the AST walk just like cold builds.
   - **Full computation**: Folds the masked provider context (`unit_provider_context_digest`, which excludes private bodies when summary-backed) and `unit_effect_multiset_digest` (ordered function signatures plus sorted per-body `RecordedEffect` reachability/generic/extern/export/layout-dependency effects collected via `typed_walk::walk_reach_stmt_impl`).

A memo hits if and only if the top-level keyed BLAKE3 digest over all `unit_placements[0..N)` matches `candidate->program_digest`. Any edit to a public signature, generic definition, effectful body (`fx` multiset), or unit set changes the unit placement digest and invalidates `.pmem`.

## Bounded Serialization & Tamper Rejection

- **Wire format**: `crux-partition-memo 1\n` followed by leading `mac <hex64>\n` and body lines (`slot`, `program`, `flags`, ordered `unit_inputs`, `unit_placements`, `reached_extern_functions`, `reached_extern_globals`, `const_for_fns`, ordered `MemoInstanceSpec` rows with encoded canonical `Type` arguments + layout type names + `is_async_poll`, and ordered `MemoCguSpec` rows with owned non-generic functions, placed instance indices, providers, generic providers, and layout types).
- **Strict limits**: `partition_memo_max_bytes` (64 MiB), `partition_memo_unit_limit`, `partition_memo_cgu_limit`, `partition_memo_instance_limit`, and `partition_memo_fn_limit` (enforced both during `parse_partition_memo` and `read_bounded`).
- **Integrity**: Reads reject symlinks/reparse points (`require_no_links`) and verify the leading keyed BLAKE3 MAC (`crux-partition-memo-mac-1\n` + body under `cache_secret`) via `constant_time_equal`. Any truncation, trailing garbage, MAC flip, unknown tag, decode error, or bound overflow cleanly rejects the `.pmem` file, logs `[partition-memo] invalid_or_tampered` under `CRUX_INTERNAL_TRACE_PARTITION_MEMO=1`, falls back to full `partition()`, and atomically republishes a valid `.pmem`.

## Materialization & `cgu_keys` Optimization

On a memo hit (`materialize_partition_memo`):

- **Pass 1**: Reuses decoded argument `Type`s via `decoded_arg_cache`, materializes `async_function` / `is_async_poll` pairs synchronously (skipping `expanding_generics`, `by_name`, `callees`, and reachability graph construction under `memo_replay`), inspects each unique generic template once (`analyze_tmpl`), prewarms single-argument parametric struct/enum instantiations once per `(owner_decl, encoded_arg)`, and partitions remaining jobs into `parallel_jobs` and `serial_jobs`.
- **Pass 2 (`run_pool`)**: Workers hold isolated thread-local `AstArena`s (`AstArenaScope`) and `Instantiator(..., memo_replay=true, memo_bail_on_write=true)` cloning bodies lock-free against read-only `program` maps; unanticipated parametric instantiations throw `MemoNeedsSerial` and finish cleanly in `serial_jobs`.
- **Pass 3 & `cgu_keys`**: `populate_memory_names` and CGU structures are reconstructed without edge expansion, while `cgu_keys` caches repeated per-template and per-layout digests across CGUs (`generic_tmpl_memo`, `layout_digest_memo`) via `std::string_view`-keyed lookups.

## Observed Measurements

Measured on Windows x64 Release (`CLYNX_DAEMON=off`) across private-body edits on 1,500-module synthetic trees (note: contention from parallel host work can add spread; quiet-host confirmation belongs to Hardening Phase):

| Workload | Baseline (`CRUX_INTERNAL_PARTITION_MEMO=off` / Cold) | With Memo | Speedup / Ratio |
| --- | --- | --- | --- |
| 1,500 modules, 4,500 instances | 88.97 ms cold | 14.50–14.60 ms | 16.3% of cold |
| 1,500 modules, 27,138 instances (59,121 reqs, async + `ArrayList`, 1,831 CGUs) | 447.24 ms median off (`483.37` ms cold) | 97.40 ms median (`90.78–102.86` ms) | 21.8% of warm off (`18.8%` best) |
