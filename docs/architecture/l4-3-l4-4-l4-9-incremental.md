# Incremental Semantic Architecture: L4.3, L4.4, L-OWN.8, L4.9, L4.10

> Status — implemented. Reviewed at `930bfb95e`.

Concrete implementation designs, file maps, and verification gates for Phase 3 follow-on rows
([design §D3](language-simplification-design.md#d3-incremental-semantic-architecture),
[roadmap §6](language-simplification-roadmap.md#6-phase-3--incremental-semantic-architecture)).
Depends on L4.2 (`summary-4` effect log/replay in `src/summary.hpp`, `src/checker.cpp:35319`) and
L4.2b (partition memo in `src/codegen/instances.cpp` / `src/build_cache.cpp`).

---

## 1. L4.3 — Instance Verdict Cache

### Design
After L4.2 eliminates whole-unit summary tainting, monomorphized checking and lowering of
repeated generic instances remains the dominant warm/cold frontend cost. L4.3 caches checked and
borrow-checked verdicts per concrete generic instance (`Function`, `Structure`, `Enumeration`,
closure environment) across incremental invocations under `--cache-root` / daemon state.

1. **Verdict Cache Key (`InstanceVerdictKey`, BLAKE3-256)**:
   - Template identity (`module:name` + template AST/body digest recorded in `summary-4` or
     template fingerprint).
   - Canonicalized substituted type arguments (`canonical_type_key` per argument, independent of
     unit ordinals).
   - Resolved layouts of value-held generic arguments (`size`, `align`, scalar/aggregate ABI class,
     `Caps` bits).
   - Resolved conformance identities used inside the instance (impl function `link_name` + defining
     unit surface digest + substituted associated types).
   - Evaluated `const` generic argument values and static assertions (`const_eval` inputs).
   - Active `@target` triple / feature predicates.
2. **Cached Verdict Record**:
   - Diagnostic pass/fail flag (never cache failing instances unless empty-error invariants hold;
     clean fail re-runs to preserve exact spans).
   - Exported instance outputs consumed by callers/lowering: `result`, `borrow_source` /
     `borrow_sources_more`, `store_into` / `store_result`, `Caps` bits, `replacement_calls`,
     `exported_receiver_view`, frame layout (`has_generic_frames`, async/generator slot types), and
     referenced external instance edges (so transitive invalidation checks leaf dependencies).
   - Bounded deserialization with per-user MAC (`crux-instance-verdict-1`, domain-separated BLAKE3),
     explicit item caps, and automatic fallback to full instance clone/check on corruption or miss
     (`InstanceCacheStale` counter via L4.1).

### File Map
| File | Hook / Symbols | Change |
|---|---|---|
| `src/checker.cpp` | `Phases::bodies()` (`:35297`), `clone_function_for_instance` (`:34075`), `instantiate_function`, `instantiate_structure` | Consult `InstanceVerdictCache` before cloning/checking template AST and before `check_borrows`; populate cache on clean pass; track `instances_reused` vs `instances_checked` L4.1 counters |
| `src/codegen/instances.cpp` | Instance collection / `merge_storage` | Consume cached instance verdict metadata without forcing re-hydration of unreached template ASTs |
| `src/build_cache.hpp`, `src/build_cache.cpp` | Store helpers, `manifest_mac`, `stream_file` | Bounded, MAC-protected binary store in `AGNI_INSTANCE_VERDICT_CACHE` or the `instance-verdicts` directory beside the cache secret |
| `src/crux.hpp` | `Program`, L4.1 counters | Add `instances_reused` / `instances_invalidated` accounting fields |

### Verification Gate
- Flip one input at a time: template body edit, substituted argument layout (`@layout::align`),
  trait conformance target, returned `from` contract, or `const` generic parameter.
- Verify exact invalidation counts (`instances_invalidated == affected`, unchanged instances show
  `instances_reused > 0`) across plain generics, nested generics, closures, and `async fn`
  instances, with byte-identical diagnostics and codegen (`--verify-incremental`).
- **Measured F27 & F30 verification (`5514bff1a`, `9c27d8fad`, `dd759619a`)**:
  - `test_l4_3_instance_verdict_cache.py` runs default-on (`!recheck_disabled()`, partition memo enabled), achieving **0** cold-to-warm stdlib `impl` invalidations (`310/310` exact reuse), `.iver` `instance_verdict_hits > 0` on generic instantiation add, and `.pmem` `[partition-memo] hit` on body-only edits.
  - F30 real instance-recheck work at `dd759619a` (with `recheck_instance_borrows` folded into `timings.counters.borrow_work`) on isolated cold Vortex (`agni build --shape vortex --seed 1 --timings`):
    - Arm A (`CRUX_INTERNAL_RECHECK_INSTANCES=off`): `borrow_runs = 124,189`, `borrow_work = 24,116,719`, `instance_verdict_misses = 32,825`.
    - Arm B (`default`, recheck-on & memo-on): `borrow_runs = 157,014` (`+26.43%`, `+32,825`), `borrow_work = 28,998,544` (`+20.24%`, `+4,881,825`), `instance_verdict_misses = 32,825`.
  - **Decision: keep default-on.** The one-time cold generic recheck cost is amortized on warm builds via `.iver` (`310/310` exact reuse) and `.pmem` hits (`CRUX_INTERNAL_RECHECK_INSTANCES=off` kill switch retained), preserving per-instance monomorphized borrow soundness.

---

## 2. L4.4 — Split Surface Hash & Early Cutoff

### Design
Today `interface_text(const Module&)` (`src/checker.cpp:38569`) serializes declaration
signatures, `@layout` annotations, `Caps` bits, `exported_receiver_view` (`:39100`), consts, and
inlineable bodies into a single digest computed by `interface_surface_hash(const Program&, size_t)`
(`src/checker.cpp:39531`). Any edit to any exported aspect invalidates every importer's summary and
CGU build cache entry even when an importer reads only one facet.

Split per-unit surface output into four independent content digests (`SplitSurfaceHash`):
1. **`decl`**: nominal names, visibility, field types (for pub fields or `ref` status), fn/method
   signatures (`parameters`, `result`, `fails`, `generics`), `borrow_from*`, `static_assert` shapes.
2. **`layout`**: `@layout::align`/`packed`/`bits`, struct/enum size & align, `Copy`/`Plain`/
   `Zeroable`/`Cleanup` `Caps` bits affecting ABI or drop placement.
3. **`borrow_export`**: parameter `replacement_calls` bits, `exported_receiver_view`, `Caps` loan
   formulas (`borrows`, `mut_borrows`, `immovable`).
4. **`inline`**: `@codegen::inline` bodies, `const fn` bodies, generic template AST fingerprints.

Each importing unit's `CheckIndex` / `summary-4` / `build_cache.cpp` manifest records a 4-bit
**consumed-facet mask** per direct/named dependency (for example: typechecking `S` pointer
arguments consumes `decl` only; holding `S` by value consumes `decl | layout`; calling `S.m()`
consumes `decl | borrow_export`; calling an `@codegen::inline` or generic fn consumes `inline`).
An upstream unit edit recomputes all four sub-hashes; importers only invalidate when `(upstream_new
^ upstream_old) & consumed_mask != 0`.

### File Map
| File | Hook / Symbols | Change |
|---|---|---|
| `src/checker.cpp` | `interface_text` (`:38569`), `interface_surface_hash` (`:39531`), `CheckIndex` | Emit `decl`, `layout`, `borrow_export`, `inline` sections and return `SplitSurfaceHash` alongside legacy hex digest |
| `src/crux.hpp` | `Program::interface_surfaces` (`:3401`), `Function::replacement_calls` (`:2444`) | Store `SplitSurfaceHash` per unit and consumed-facet bitmasks recorded during resolution/typecheck/borrowing |
| `src/summary.hpp`, `src/summary.cpp` | `crux-summary-4` / `-5` header & importer dependency records | Persist per-dependency `(unit_key, mask, split_digests...)` for early cutoff |
| `src/build_cache.hpp`, `src/build_cache.cpp` | CGU key computation (`:82`, `:113`), `crux-cgu-manifest 4` | Feed only consumed dependency facets into codegen manifest keys (preserving `replacement_calls` sensitivity for borrow-only edits that affect CGU drop/move lowering) |
| `src/daemon_cache.hpp` | `interface_surface_hashes` (`:239`) | Store split hashes in `WarmProgramCache` |

### Verification Gate
- Flip one independent fact at a time on an upstream library module: a non-inline fn body comment
  (zero facets changed), a `replacement_calls` bit on an unused fn, a `@layout::align` on an
  only-by-reference type, a written receiver view on an uncalled method, and an `@codegen::inline`
  body.
- Assert only callers whose `consumed_mask` intersects the changed facet re-key; restore clean
  match against fresh cold build.

---

## 3. L-OWN.8 — Receiver Views & Explicit `autoref`

### Design
Currently `src/borrowing.cpp:7296` restricts inferred receiver views (`inferred_receiver_view`) to
same-module calls (`callee_unit == current_unit`), falling back to `exported_receiver_view`
across module boundaries. Moving a helper to a sibling module silently widens self-borrows.
Meanwhile `autoref_two_phase` (`src/borrowing.cpp:3744`) detects compiler-inserted `&mut` autoref
receivers via `arg.span.start == operand.start && arg.span.end == operand.end`, which breaks
under macro/formatter span transformations.

1. **Explicit `autoref` Flag**:
   - Add `bool autoref = false;` on `Expr` (`src/crux.hpp`) set when `checker.cpp` inserts implicit
     `&`/`&mut` receiver borrows in method calls.
   - Replace span equality (`arg.span.start == operand.start && arg.span.end == operand.end`) in
     `autoref_two_phase` (`src/borrowing.cpp:3744-3750`) with `arg.autoref` (`arg.kind ==
     Expr::Borrow && arg.autoref`).
2. **Extract `resolve_call_receiver_view`**:
   - Consolidate the receiver-view eligibility and candidate selection logic scattered across
     `src/borrowing.cpp:5064-5110`, `:6640-6660`, and `:7290-7306` into one helper
     `resolve_call_receiver_view(program, receiver_views, current_unit, call)`.
3. **Package-Scoped Inference + Boundary Diagnostics**:
   - Broaden eligibility in `resolve_call_receiver_view` from `callee_unit == current_unit` to
     `program.units[callee_unit]->package_id == program.units[current_unit]->package_id`.
   - Store `inferred_receiver_view` entries in a **package-internal section** of `summary` (never
     hashed into external `interface_surface_hash` / L4.4 external `borrow_export`), preserving
     NN rule N13 while hashing package-internal edges under L4.1 `summary_view_edges`.
   - At cross-package boundaries (`package_id` mismatch): apply `exported_receiver_view` (or whole
     `self`); on conflict (`E0202`), emit an actionable suggestion/fix-it quoting
     `format_receiver_view` (`src/checker.cpp:38520`) for the publisher, and show the effective
     view in LSP hover (`src/lsp/features_navigation.cpp:864-895`) and `api-diff`.

### File Map
| File | Hook / Symbols | Change |
|---|---|---|
| `src/crux.hpp` | `Expr` | Add `bool autoref = false;` |
| `src/checker.cpp` | Method-call `&`/`&mut` insertion sites (`resolve_receiver_view` `:38436`, `format_receiver_view` `:38520`) | Set `borrow->autoref = true;` on implicit method autoref |
| `src/borrowing.cpp` | `autoref_two_phase` (`:3744`), `ReceiverViewLookup` (`:2224`, `:10552`), call sites (`:5093`, `:6640`, `:7290`) | Replace span-eq with `arg.autoref`; extract `resolve_call_receiver_view`; use `package_id` equality instead of unit equality |
| `src/summary.hpp`, `src/summary.cpp` | Summary writer/reader | Separate package-internal `inferred_receiver_view` section excluded from external `interface_surface_hash` |
| `src/lsp/features_navigation.cpp` | `ownership_hover_notes` (`:864`) | Display effective receiver view (package-inferred vs exported) on call/method hover |

### Verification Gate
- Two modules inside one package call a private/pub method with disjoint field borrows without
  `.{...}` and compile cleanly; splitting into two packages rejects with `E0202` + fix-it text.
- Incremental callee field-access edit triggers package-internal summary invalidation and passes
  clean == incremental; C++ regression probes covering implicit autoref vs explicit `f(&mut x, x)`.

---

## 4. L4.9 — Per-Package Checked Snapshots

### Design
`src/std_snapshot.cpp` currently hydrates `shipped_std` units from MAC-checked binary `.cxmod`
snapshots when `std_snapshot` eligibility holds, allowing downstream packages to skip checking std
bodies and interfaces cleanly. L4.9 generalizes the mechanism into **per-package checked
snapshots** (`.cxpkgmod` / generalized `.cxmod`) so a multi-package workspace checks only the
edited package and affected dependents.

1. **Snapshot Format Generalization**:
   - Parameterize `snapshot_mac_domain` / headers in `src/std_snapshot.cpp:25-27` with package
     identity, `SplitSurfaceHash` (`decl`, `layout`, `borrow_export`, `inline` from L4.4),
     package-internal vs external visibility (`pub(pkg)` symbols visible within package only,
     external snapshots hydrate only `pub` surface + inline/generic templates), and `fx` /
     `InstanceVerdict` export tables (L4.2 / L4.3).
   - Keep strict completeness checks (`std_snapshot.cpp:5929+`, `6281+`): missing `conformance`,
     incomplete `synthesized_methods`, dropped `Caps`, or bad MAC immediately rejects the snapshot
     and falls back to fresh `check()`.
2. **Driver & Module Loader Integration**:
   - Build topological package DAG from manifest/workspace; load clean upstream packages via checked
     snapshot hydration (`hydrated == true`) before running `Phases::bodies` on the dirty package.
   - A private body edit inside package `P` bumps no external `SplitSurfaceHash` facet ->
     re-checks `P` only; downstream packages reuse cached snapshots/CGUs untouched.

### File Map
| File | Hook / Symbols | Change |
|---|---|---|
| `src/std_snapshot.hpp`, `src/std_snapshot.cpp` | `write_std_snapshot`, `hydrate_std_snapshot_program` | Generalize from `shipped_std` singleton to any dependency package key + `SplitSurfaceHash` verification; retain strict completeness rejection |
| `src/modules.cpp`, `src/crux.hpp` | `Program`, `Unit::snapshot_hydrated` | Track per-package `snapshot_hydrated` and topological package load order |
| `src/main.cpp`, `src/project_main.cpp` | Snapshot build/lookup root under `.agni/compiler/packages/` | Write package snapshot after clean check; reuse on downstream checks unless invalidated by L4.4 mask |

### Verification Gate
- Field-by-field parity test comparing snapshot hydration against fresh `check()` for structs,
  enums, conformances, generic instances, `fx` records, and inline bodies; corruption/truncation
  injection triggers clean rejection + fresh recheck fallback.
- Multi-package benchmark: private edit in leaf/mid package skips rechecking upstream packages and
  cuts incremental edit work cleanly.

---

## 5. L4.10 — Parallel Body Checking via `BodyResult`

### Design
`Phases::bodies()` (`src/checker.cpp:35297`) currently typechecks every function body serially
because `Checker` mutates shared `Program` vectors (`result_shapes`, `async_polls`,
`structure_instances`, `enumeration_instances`, diagnostic `Source` vectors, and `body_effects`).

Introduce a thread-local / per-task `BodyResult` accumulator merged deterministically after
parallel execution:
1. **Shared Immutable Prefix**: After signature/layout/conformance resolution finishes serially,
   freeze `Program`'s module declarations and lookup tables. Pre-assign deterministic base symbol IDs
   per function slot (or allocate local symbol IDs within `[fn_base + local_seq]` intervals).
2. **Worker Isolation (`BodyResult`)**:
   - Each non-hydrated function (or small chunk of functions in deterministic rank order) runs with
     a worker-local `BodyResult` capturing:
     - Emitted `Diagnostic`s and warnings (with unit/fn sort key).
     - Newly instantiated `Structure` / `Enumeration` / `ResultShape` / closure env requests (using
       content-addressed canonical keys rather than sequential push indices).
     - Recorded L4.2 `SummaryEffect` entries and L4.1 counters.
     - Function body AST (`fn.body`, `fn.inferred_receiver_view`, `fn.replacement_calls`).
   - Generic instantiation requests that allocate shared AST nodes serialize through canonical
     interning or resolve in a deterministic post-pass merge.
3. **Deterministic Serial Merge**:
   - Iterate `BodyResult`s in fixed `(unit_index, fn_index)` source order to append diagnostics,
     deduplicate canonical instances, merge `body_effects`, and populate `Program` tables.

### File Map
| File | Hook / Symbols | Change |
|---|---|---|
| `src/checker.cpp` | `Checker`, `Phases::bodies()` (`:35297`) | Split per-function checking state into `BodyResult`; dispatch via existing `codegen/pool` worker pool (`crux_frontend` already links `src/codegen/pool.cpp` per `CMakeLists.txt:362`); deterministic index-order merge |
| `src/crux.hpp` | `Program`, type/result interners | Isolate or synchronize type interning and canonical shape lookup across workers |

### Verification Gate
- Byte-identical diagnostics, LLVM IR, summaries, and binaries between `--jobs 1` and `--jobs N`
  across stdlib and conformance suites.
- Clean **TSan (`AGNI_SANITIZE_THREAD`)** pass running `Phases::bodies()` in parallel across the
  full fast test suite with zero data races.
