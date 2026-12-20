# Agni Coordinated Simplification Roadmap

> Status — accepted. Reviewed at `47315adec`.

> **Design accepted. Release on hold.** The last section evaluates v17 and pkg15, including the local changes on Agni `47315adec` and packages `942f1a165`. Earlier measurements and release decisions apply to the revisions identified there.

> Historical decisions for Agni `0.5.0` RC (2026-12-16); approved decisions applied: **KEEP `params`** (`AS-11`), keep explicit `<ref T>` (`UQ-01`), keep `discard` (`UQ-02`), keep `new T`/`try new T`/`new fn` (`UQ-03`), Phase 0 `AS-20` frozen baseline + Phase 4 + RC matched verification.
> Evidence, findings table & Phase 4 outcomes: [agni-simplification-review.md](agni-simplification-review.md).
> Builds on: [language-simplification-roadmap.md](language-simplification-roadmap.md) (105/109 rows landed).

## 1. Classification, Ranking & Top Five Priorities

### 1.1 Decision Buckets

- **Phase 0 — Establish Trustworthy Evidence (No language changes):** `AS-01` (rebuild `HEAD`, refresh 8 stale + 2 absent lockfiles, quiet-host baselines), `AS-02` (sync 8 spec/manual drifts + Intro vs Reference tiering + `params` docs), `AS-10` (investigate redundant stdlib checking & snapshot reuse), `AS-17` (profile incremental link latency), `AS-20` (build 25-program everyday benchmark suite & capture **frozen Phase 0 baseline** BEFORE Phase 1).
- **Phase 1 — Adopt Existing Improvements:** `AS-04` (split overloaded `W0928` → `W0938` needless-discard, add `W0939` return-move lint, add `--code` and `--test` to `agni fix`), `AS-05` (mechanical + reviewed cleanup of 9,906 per-inv / 9,832 unique prepared-tree warnings & 193 `W0930` `impl unsafe` assertions), `AS-18` (simplify recurring `begin_call`/`end_call` resource cleanup in `sql-wire` & peers with scoped `defer`).
- **Phase 2 — Simplify Libraries & Packages:** `AS-06` (unify non-overloaded `std::sql` sync/async vocabulary while preserving `params` `*_args`, and remove 18 equivalent + 1 adaptable `slice::find` free-fn/method pairs), `AS-07` (canonical empty-slice helper `std::slice::empty<T>()`), `AS-08` (standardize `StringView` over `<ref T: Text>` in `s3`, `redis`, high-fanout APIs, leveraging existing `&String` → `StringView` coercion).
- **Phase 3 — Gated Language Changes & Preservation (`AS-11`):** `AS-03a` (retire `gen fn`/`yield`), `AS-03b` (remove `@layout::cb_element`), `AS-11` (**Retained by decision** — preserve `params`, document, and expand compiler/LSP/formatter regression coverage), `AS-03c` (prototype/verify `match` guards), `AS-03d` (verify `reflect c struct` / `bind-c`), `AS-09` (verify `consume self` vs safe destructuring), `AS-12`–`AS-16` (default retain unless clearly simpler & proven safe), `AS-19` (audit implicit behavior & resolved `Deref` hops).
- **Phase 4 — Verify & Maintain:** Full ecosystem validation, `AS-20` post-Phase-1/2/4 re-runs & before/after comparison, `AS-21` (lightweight F1–F8 complexity review gate).
- **Protected & Retained-by-Decision Features (Keep unchanged):** `distinct`, `c struct`/`c enum`/`c union`/`c opaque`, `linear struct`/`<linear T>`, `fails E` + `Result<T, E>`, `Fn`/`FnMut`/`FnOnce` + `fn(...)` pointers, `if let`/`while let`/whole-value destructuring, `=> expr;` named functions, `..` defaulted struct init, `wraps`, `L10.4`/`L10.5`/`L10.9` async borrowing + flow-based `pin`, associated types + `own I`, explicit call-site `move`, bounded `@meta` + `const for`, **`params` variadics (`AS-11`)**, **explicit `<ref T>` (`UQ-01`)**, **`discard` (`UQ-02`)**, and **`new T` / `try new T` / `new fn` (`UQ-03`)**.

### 1.2 Priority Ranking Matrix (All Performance Effects Labeled as Hypotheses Until Measured)

| Rank | ID | Phase | Change | Dev Benefit | Safety Impact | Perf Hypothesis | Impl Cost | Migration Burden | Confidence | Approval |
|---:|---|---:|---|---|---|---|---|---|---|---|
| 1 | `AS-01` | 0 | Rebuild `HEAD`, prepare 10 blocked pkgs, quiet-host baselines | Very High (unblocks all) | Neutral | Baseline enabler | Low | Low (lockfiles) | High | Independent |
| 2 | `AS-04` | 1 | Split `W0928`→`W0938`, add `W0939` (`return move`), `agni fix --code` | Very High | Positive (separates ignored errors) | Hypothesis: `<1%` lint cost | Low | Non-breaking | High | Independent |
| 3 | `AS-05` | 1 | Ecosystem lint & `W0930` `impl unsafe` sweep (25 pkgs + stdlib) | Very High | Positive (cuts 193 redundant `unsafe`) | Hypothesis: neutral | Low | ~3,672 auto + ~6,160 review | High | Independent |
| 4 | `AS-06` | 2 | Unify `std::sql` vocabulary (keep `*_args`) + remove 18+1 `slice`/`ArrayList` dupes | High | Positive (eliminates API inversion) | Hypothesis: neutral | Low-Med | Medium (direct modernization) | High | Coordinated |
| 5 | `AS-17` | 0 | Profile incremental link latency (`970 ms` vs `4.7 ms` codegen) | High | Neutral | Hypothesis: major edit-loop win | Medium | None | High | Independent |
| 6 | `AS-18` | 1 | Scoped `defer` for recurring `end_call()` cleanup (`sql-wire`, etc.) | High | Positive (eliminates missed cleanup) | Hypothesis: neutral | Low | Internal refactor | High | Independent |
| 7 | `AS-08` | 2 | `StringView` over `<ref T: Text>` (`s3`, `redis` 60/44/39, `stdlib`) | High | Neutral | Hypothesis: fewer monomorphs | Low | Low (`&String`→`StringView` exists) | High | Coordinated |
| 8 | `AS-02` | 0 | Sync 8 spec/manual drifts + Intro vs Advanced Reference + `params` docs | High | Positive (accurate docs) | None | Low | None | High | Independent |
| 9 | `AS-10` | 0 | Investigate redundant stdlib checking & `std_snapshot` reuse | High | Neutral | Hypothesis: check-time win | Medium | None | Medium | Independent |
| 10 | `AS-07` | 2 | Canonical empty-slice helper (`std::slice::empty<T>()`) | High | Neutral | Hypothesis: neutral (zero alloc) | Low | Additive | High | Independent |
| 11 | `AS-20` | 0/1/2/4 | Build 25 everyday-program suite; frozen Phase 0 baseline + Phase 1/2/4 re-runs | High | Neutral | Measurement instrument | Medium | None | High | Independent |
| 12 | `AS-03a` | 3 | Retire experimental `gen fn`/`yield` (reopen `LD-030`) | Medium | Positive (drops `E0209` fork) | Hypothesis: neutral/smaller | Low | Zero (0/0 uses) | High | Approved |
| 13 | `AS-03b` | 3 | Remove unsupported `@layout::cb_element` from advertised surface | Low | Neutral | None | Low | Zero (0/0 uses) | High | Independent |
| 14 | `AS-19` | 3 | Audit implicit behavior & instrument resolved `Deref` hops | Medium | Positive (local readability) | Hypothesis: neutral | Medium | None (audit first) | Medium | Design Decision (if cap) |
| 15 | `AS-11` | 3 | **Keep `params`** (55 `std::sql` decls): document & add regression coverage | Medium | Positive (locks stack-pack safety) | Neutral (zero heap alloc) | Low | None (retained) | High | **Retained by decision** |
| 16 | `AS-03d` | 3 | Investigate `reflect c struct` / `bind-c` dylib-table alternatives | Low-Med | Neutral | Hypothesis: neutral | Medium | `bind-c` + `dylib` tests | Medium | Design Decision |
| 17 | `AS-09` | 3 | Investigate `consume self` vs safe destructuring (reject `forget`) | Low | High bar (must match exact drops) | Hypothesis: neutral | Low-Med | 2 stdlib sites if proven | Medium | Design Decision |
| 18 | `AS-03c` | 3 | Prototype `match` arm guard removal (test ordered fallthrough) | Low | Neutral (preserve single eval/no move) | Hypothesis: neutral | Medium | Zero (0/0 uses) | Low-Med | Design Decision |
| 19 | `AS-21` | 4 | Formalize lightweight F1–F8 complexity review checklist | Medium | Positive (prevents future bloat) | None | Low | None | High | Independent |
| 20 | `AS-12`–`16` | 3 | Private `ref` (`AS-12`), sealed task caps (`AS-13`), `defer await` (`AS-14`), `.{...}` (`AS-15`), `Foo { move a }` (`AS-16`) | Low-Med | Varies (see §2) | Hypotheses: measure F4 | Low-Med | Varies | Low-Med | Design Decision |

### 1.3 Revised Top Five Priorities
1. **`AS-01` (Trustworthy `HEAD` baseline & package unblocking):** Rebuilds stale compiler binary, prepares the 10 blocked packages (8 stale + 2 absent lockfiles), and establishes matched 5-rep quiet-host baselines (`daemon` & `--no-daemon`, `dev` & `release`).
2. **`AS-04` + `AS-05` (Fix `W0928` overloading, add `agni fix --code`/`--test` & `W0939`, clean up 25 packages):** Separates 1,941 machine-fixable needless `discard`s (`W0938`) from 1,196 review-required ignored errors (`W0928`), adds typed return-move lint (`W0939`), and removes 193 compiler-verified `W0930` redundant `impl unsafe` assertions (174 in `weft`) after cross-target review.
3. **`AS-06` (`std::sql` non-overloaded unification & 18+1 stdlib duplicates):** Fixes the active sync/async `_sv` inversion and deprecates 18 equivalent + 1 adaptable (`slice::find`) free-fn/method pairs.
4. **`AS-17` + `AS-10` (Incremental link latency & stdlib snapshot reuse):** Attacks the real edit-loop bottlenecks observed in `dev_priv_edit` (`970 ms` linking + 99 stdlib bodies checked vs `4.7 ms` codegen) without touching language syntax.
5. **`AS-18` + `AS-08` (Resource-cleanup ergonomics & `StringView` standardization):** Replaces repetitive manual `self.end_call()` cleanup in `sql-wire` (94 sites in `pg/conn.agni`) with properly scoped `defer`, and converts high-fanout `<ref T: Text>` wrappers (`s3`, `redis`) to `StringView`.

---

## 2. Sequenced Execution Plan (Phases 0–4)

*Priority order (§1.2) differs from dependency order below: evidence items (`AS-01`, `AS-10`, `AS-17`, `AS-20`) run in Phase 0 so later decisions rest on measurements, while unrelated cleanup (`AS-04`, `AS-05`, `AS-18`) does not wait for unresolved compiler optimizations (`AS-10`, `AS-17`).*

### Shared Measurement Protocol (Applies to All Performance-Sensitive Items)
Run matched A/B comparisons on identical hardware, compiler SHA, dependencies, cache state, and concurrency (`-j`): **clean check/build, warm no-op, private body edit, public signature edit, new generic instance** across both **daemon and `--no-daemon`** and **debug (`O0`) and optimized (`O2`)** profiles. Report raw samples (>=5 reps, more if noise obscures effect), median, and spread (IQR/min-max). Run wall-time measurements **separately** from `--verify-incremental`, sanitizers, and extra instrumentation. Record compiler work counters (`bodies_checked`, `borrow_runs`, `instances_requested`, `instances_created`, `partition_keys_recomputed`), peak RSS, binary/object size, and runtime throughput/latency/allocations where applicable. Project F4 budgets (`<=1%` edit time, `<=5%` borrow-heavy check) are outer bounds; investigate any repeatable regression.

---

### Phase 0 — Establish Trustworthy Evidence

#### `AS-01` — Rebuild Matching `HEAD` Toolchain, Prepare Lockfiles & Capture Baselines
- **Stage:** Implementation (tooling/measurement). **Status:** **Implemented and verified** (`HEAD` `92656fe43`, LLVM `23.1.1`; 8 stale + 2 new lockfiles refreshed; 25/25 `agni check` + `agni test` exit 0). **Approval:** Independent.
- **Paths:** `build-release/`, `clynx-packages/packages/*/agni.lock`, `docs/architecture/vortex-edit-baselines.md`.
- **Dependencies:** None.
- **Change:** Rebuild `agni`/`agnic` from `cairn` `HEAD` (`79ca0f8c7` or current); run `agni fetch` on the 8 stale (`cord`, `http3`, `knot`, `loom`, `rhift`, `veyl`, `warp`, `weft`) and 2 absent-lockfile (`seam`, `spool`) packages; capture matched 5-rep quiet-host baselines (`daemon` & `--no-daemon`, `O0` & `O2`).
- **Compat / Migration:** Non-breaking lockfile updates.
- **Tests / Perf / Rollback:** 25/25 `agni check` + `agni test` pass; baseline JSONs archived with compiler SHA. Revert lockfiles if any resolution fails.

#### `AS-02` — Sync Spec/Manual/Summary Contradictions & Tier Documentation
- **Stage:** Implementation (docs). **Status:** **Implemented and verified** (all 8 drifts resolved; Intro vs Advanced Reference split in `docs/manual/README.md`; `params` documented in `11-arrays-views.md`; `gen_features.py --check` & `gen_diagnostic_index.py --check` exit 0). **Approval:** Independent.
- **Paths:** `docs/Agni_Language_Spec.md`, `docs/manual/{README,06-borrowing,13-diagnostics}.md`, `docs/architecture/language-review-summary.md`.
- **Dependencies:** None.
- **Change:** Fix all 8 verified drifts (receiver-view scope, removed `inline fn`, `Crux`/`Agni` naming, stale future-tense, `E0212` table, `L-OWN.6` summary, dead `cb_element` mention); split Manual TOC into Core Language vs Advanced Reference (`linear`, `pin`, `@meta`/`const for`, C ABI/GPU layout, `asm`, `unsafe`).
- **Tests / Rollback:** `agnic doc --check-conventions` & manual suite pass 100%; `git revert`.

#### `AS-10` — Investigate Redundant Standard-Library Checking & Snapshot Reuse During Incremental Compilation
- **Stage:** Investigation. **Status:** **Investigated — verified working on HEAD** (`std_snapshot_hit = 1`, 50–59 stdlib units hydrated in ~15 ms, `resolve_and_typecheck` 375 ms → 49 ms; residual `load_modules` 422–556 ms & `pkg_snapshot_hits = 0` documented for future work). **Approval:** Independent.
- **Paths:** `src/{main.cpp,std_snapshot.cpp,stdlib_cache.cpp,modules.cpp,analysis_session.cpp}`.
- **Dependencies:** `AS-01`.
- **Change:** Trace eligibility, cache lookup, `std_snap_ctx_digest`, hydration (`std_hydrated_units > 0`), and all-or-nothing fallback on a matching `HEAD` build (`--no-daemon` vs `--daemon`) to determine why `dev_priv_edit` checked 99 stdlib bodies with `std_snapshot_hit = 0`. Implement fix only after root cause is confirmed.
- **Tests / Perf / Rollback:** Matched A/B per Shared Protocol; separate `--verify-incremental` bit-identity test + stdlib edit invalidation test. Revert if `--verify-incremental` diverges.

#### `AS-17` — Profile Incremental Linking Latency & Unexplained Build Time
- **Stage:** Investigation. **Status:** **Investigated — no change needed** (historical `970 ms` reproduced as host contention: busy `2,082 ms` vs quiet `39.3 ms`; PDB + `capture_linker` `39.3 ms` beats `--debug=none` `52.2 ms`; `windows-debug-link.md` affinity cap kept intact; `--verify-incremental` passed). **Approval:** Independent.
- **Paths:** `src/{main.cpp,link/link_plan.cc}`, `docs/architecture/windows-debug-link.md`.
- **Dependencies:** `AS-01`.
- **Change:** Reproduce `dev_priv_edit` (`970 ms` link vs `4.7 ms` codegen) on matching `HEAD`; separate `lld-link` startup, affinity-capped thread count (`capture_linker`), object input volume, PDB/debug emission, project-tool overhead, and validation. Distinguish wall time from summed parallel worker CPU time.
- **Tests / Perf / Rollback:** Matched A/B on `bench_app` and large multi-CGU builds (Win64 PDB + Linux `lld`); preserve cross-`-j` PDB determinism. Revert any linker flag causing non-determinism or debug-info regression.

#### `AS-20` — Build Repeatable 25 Everyday-Program Simplicity Benchmark Suite & Frozen Phase 0 Baseline
- **Stage:** Implementation & Verification (Phase 0 & Phase 4). **Status:** **Implemented and verified** (`benchmarks/everyday/`: 25/25 verified in `baseline_phase0.json` and `baseline_phase4.json`; `discard` 30 → 26 [-13.3%], `06_unicode_text` instances 244 → 241 & std bodies 86 → 73, `09_slice_ops` uses `slice::empty<i32>()`, median binary size 312,832 B unchanged). **Approval:** Independent.
- **Paths:** `benchmarks/everyday/` (`run_suite.py`, 25 `.agni` programs, `baseline_phase0.json`, `baseline_phase4.json`).
- **Dependencies:** `AS-01` (must capture frozen Phase 0 baseline BEFORE Phase 1 edits).
- **Change:** Build and run 25 real everyday tasks across ordinary functions, files/IO, text/strings, JSON, slices, errors/`try`/`wraps`, callbacks/`Fn*`, generics/interfaces, SQL (including `params` `exec_args`), HTTP, async/await, threads/atomics, linear resources, and descriptor structs (`..`). Track: LOC, explicit `move`/`discard`/`from`/`unsafe`/`@` counts, compiler work counters via `--timings`, wall time (5 reps, raw/median/IQR), peak RSS, and binary size. Re-run under matched-revision A/B rules after Phases 1, 2, and 4. Compare against C, Rust, or Go **only** where safety guarantees and workloads align.

---

### Phase 1 — Adopt Existing Improvements

#### `AS-04` — Split Overloaded `W0928`, Add `W0939` (`return move`) & Per-Code `agni fix --code`
- **Stage:** Implementation. **Status:** **Implemented and verified** (`W0928` discarded-error only, `W0938` needless `discard`, `W0939` redundant return `move`, `agni fix --code` & `--test`; `test_as04_lint_and_fix.py` 2/2, `migrate-fixit`, `l8-2-discard-lint` passed). **Approval:** Independent.
- **Paths:** `src/{lint.cpp,diagnostic_rules.hpp,diagnostic_index.inc,project_main.cpp}`, `tests/`.
- **Dependencies:** `AS-01`.
- **Change:**
  1. Keep `W0928` strictly for discarded error payloads (no fix, matching `diagnostic_index.inc:142`); move `check_needless_discard` (`lint.cpp:1206-1264`) to free code **`W0938`** (machine-applicable fix; preserves `Result`, `linear`, `discard move x`, `discard r`). Update docs/editor/formatter/LSP tables.
  2. Add **`W0939`** for redundant explicit `move` in `move_return_value`-eligible return positions (`return move x;`, `return ok(move x);`, `return err(move e);`), with machine-applicable fix verified via `return_move_place`. Keep repeated receiver type names (`self: &Foo` vs `self: &Self`) as a style convention, not a default warning.
  3. Add `--code W09xx` filter to `agni fix` (`project_main.cpp:3352-3460`) so teams can apply specific safe fix families incrementally.
- **Compat / Migration:** Non-breaking warning split (note `W0928` suppression comments on needless `discard` should accept `W0928` or `W0938` during transition).
- **Tests / Perf / Rollback:** Negative tests proving `W0938` never strips `discard move` on non-Copy/cleanup types or `discard r` on loans, and `W0939` never strips `move` through `&`/`&mut`/`own`. Verify `--lint` overhead `<1%`. Rollback: disable `W0939` by default if false positive rate >0%.

#### `AS-05` — Ecosystem Lint & Compiler-Verified `W0930` `impl unsafe` Cleanup Sweep
- **Stage:** Implementation. **Status:** **Implemented and verified** (499 mechanical fixes across 45 stdlib files; ~3.9k mechanical fixes across all 25 packages via `agni fix --code ... --test`; **184/193 `W0930` removed** across `weft` 174, `syn` 4, `tally` 4, `s3` 2 after 3-target verification; **`seam`'s 9 `W0930` retained** due to pre-existing Linux/macOS compile errors blocking cross-target proof; `W0928`/`W0925`/`W0927`/`W0920`/`W0932` untouched; 25/25 `agni check` + `agni test` exit 0). **Approval:** Independent.
- **Paths:** `stdlib/`, 20 non-clean packages in `clynx-packages/packages/*`.
- **Dependencies:** `AS-01`, `AS-04`.
- **Change:** Separate cleanup into two tracks:
  1. *Mechanical (`agni fix --code ...` + `--test`):* Apply `W0938` (1,941 per-inv needless `discard`), `W0920` (947), `W0933` (392 redundant `from`, preserving meaningful field provenance), `W0921` (212), `W0922` (126), `W0939` (up to 2,933 return-move token edits in `stdlib` + packages), `W0934`/`W0935`.
  2. *Review-required:* Audit `W0930` (**193** compiler-verified redundant `impl unsafe` assertions: `weft` 174, `seam` 9, `syn` 4, `tally` 4, `s3` 2) across all supported targets (`windows-x64`, `linux-x64`, `macos-arm64`), feature flags, and generic bounds before removal; triage `W0928` discarded errors (1,196), `W0932` `SAFETY` tags (2,961), and `W0925` lossy casts (1,772) separately — never auto-strip.
- **Tests / Rollback:** Cross-target `agnic check --target linux-x64` & `--target macos-arm64` + full `agni test` per package. Revert individual package PR on any failure.

#### `AS-18` — Simplify Recurring Resource-Management Cleanup (`sql-wire` & Peers)
- **Stage:** Implementation (package refactor). **Status:** **Implemented and verified (unit/program tests; no live DB)** (narrowly scoped `defer self.end_call();` applied across 10 `pg/conn.agni` functions; `prepare`/`fetch`/`close_cursor`/`wait_notification` and `mysql`/`tds` kept explicit for ordering/interrupt hand-off; `sql-wire` check & 2+1 tests pass, live wire paths unexercised without DB). **Approval:** Independent.
- **Paths:** `packages/sql-wire/src/{pg,mysql,tds}/conn.agni` (and audit peer packages for manual begin/end pairs).
- **Dependencies:** `AS-01`.
- **Change:** Replace repetitive manual `self.end_call()` (**94** sites in `pg/conn.agni`, **21** in `mysql/conn.agni`, **8** in `tds/conn.agni`) with narrowly scoped `defer self.end_call();` **only** where block exit matches exact unregistration timing:
  - Direct function-block `defer`: 11 single-call functions (`execute_batch_pipeline` 26 sites, `describe_columns` 9, `copy_out_next_chunk` 7, `exec_simple_internal` 4, etc.).
  - Loop-body-scoped `defer`: retry loops (`PgConn.execute`, `open_cursor`) so unregistration runs exactly once before `continue`.
  - Inner-block-scoped `defer`: before `bind_row()`/`close_cursor()` re-entry (`open_cursor`, `fetch`) and before returning `&mut self` borrows (`copy_in`, `copy_out`).
- **Tests / Perf / Rollback:** Unit + wire tests covering normal exit, error return, retry-on-stale-statement, cancellation, cursor close-on-bind-error, and `copy_in`/`copy_out` lifetime. Verify zero runtime/allocation regression. Revert per-function if any registration ordering differs.

---

### Phase 2 — Simplify Libraries & Packages

#### `AS-06` — Unify Non-Overloaded `std::sql` Vocabulary & Remove 18+1 Free-Fn/Method Pairs
- **Stage:** Implementation (coordinated, no shims). **Status:** **Implemented and verified** (19 duplicate free fns removed from `std::slice`/`ArrayList` with 225 stdlib, 45 package, and 148+ repo test sites updated; unified `std::sql` across all 9 sync/async types, removed all `*_sv` methods, preserved all `params` `*_args` methods; 282/282 stdlib + 25/25 packages + 7/7 CTests pass). **Approval:** Coordinated Release.
- **Paths:** `stdlib/std/{sql/conn.agni,sql/async_sql.agni,sql/pool.agni,slice.agni,collection/array_list.agni}`, `warp`, `sql-wire`, `sql-sqlite`, `sql-odbc`, `spool`, `sql-table`.
- **Dependencies:** `AS-01`, `AS-05`.
- **Change:**
  1. **SQL vocabulary (respecting no method overloading, `Spec:166`):** Standardize `exec(sql: StringView, params: Slice<SqlParam>)`, `query_rows(sql: StringView, params: Slice<SqlParam>)`, `query<T>`, `query_one<T>`, `scalar<T>`, `cursor`, `prepare(sql: StringView)`, `exec_stmt(&SqlStatement)`, `exec_args` across `SqlExecutor`, `Connection`, `Tx`, `Savepoint`, `PooledConn`, `AsyncConnection`, `AsyncTx`, `AsyncPooledConn` (and `Statement`/`AsyncStatement` taking `params: Slice<SqlParam>`), removing all `*_sv` methods in a coordinated cutover (0 shims).
  2. **19 stdlib pairs:** Remove the **18 equivalent** free functions (`ArrayList` 2 + `std::slice` 16) in favor of methods, and remove `std::slice::find(view, value: T)` (`slice::find(v, x)` → `v.find(&x)`).
- **Tests / Perf / Rollback:** Full `std::sql`, `warp`, `sql-*`, `spool` test suites across `cairn` and `clynx-packages`; `git revert` across coordinated release commits.

#### `AS-07` — Standardize Canonical Empty-Slice Helper (`std::slice::empty<ref T>()`)
- **Stage:** Implementation. **Status:** **Implemented and verified** (`@runtime::lang_item("slice_empty")` on `pub fn empty<ref T>(): Slice<T>` in `stdlib/std/slice.agni` — not `Slice.empty()` due to `checker.cpp:35701` sealed-method rule — plus `StaticEmptySlice` origin tracking requiring `SharedReference && slice()` in `checker.cpp:9673,35420,35994`; `test_as07_empty_slice.py` passes; 86 `[0]`-array workarounds replaced in packages). **Approval:** Independent.
- **Paths:** `stdlib/std/slice.agni`, `clynx-packages/packages/{warp,rhift,...}`.
- **Dependencies:** `AS-01`.
- **Change:** Provide `pub fn empty<T>(): Slice<T>` in `std::slice` (`ptr = dangling<T>()`, `len = 0`, aligned, non-null, zero heap allocation, static lifetime) as the single canonical empty-slice helper (`Slice.empty()` is rejected by `checker.cpp:35701` because sealed `Slice` methods require `self: Self`). Replace `let empty: T[0] = []; &empty[..]` workarounds across packages.
- **Tests / Perf / Rollback:** Prove valid non-null aligned representation & static lifetime; verify zero allocation and clean package tests.

#### `AS-08` — Standardize `StringView` Over `<ref T: Text>` in High-Fanout APIs
- **Stage:** Implementation (coordinated). **Status:** **Implemented and verified** (36 stdlib fns + ~348 package fns across 14 packages converted to `StringView` using existing `&String` → `StringView` coercion; `06_unicode_text` instances 244 → 241 & std bodies 86 → 73; 25/25 packages pass). **Approval:** Coordinated Release.
- **Paths:** `packages/{s3,redis,spool,warp,loom,cord,skein,tally,smtp,sql-table}`, `stdlib/std/string/unicode.agni`.
- **Dependencies:** `AS-01`, `AS-05`.
- **Change:** Convert read-only `<ref T: Text>` parameters to `StringView` (starting with `s3/src/config.agni` where 8/8 `S3Config.custom` calls already pass `StringView`/literals, and `redis` — **60** generic text fns package-wide, **44** in `client.agni`, **39** directly on `RedisClient`), leveraging existing contextual `&String` / `&mut String` → `StringView` coercions (`src/checker.cpp:18969-19005`). Preserve owned `String` parameters where inputs are stored without copying. Do not force `@codegen::inline` without measured evidence.
- **Tests / Perf / Rollback:** Count added `.view()` edits per package; matched A/B measuring `instances_created`, `ir_instructions`, binary size, check/codegen wall time, and runtime allocations. Retain thin forwarding wrapper on any method with unacceptable caller churn.

---

### Decision Checkpoint (Between Phase 2 and Phase 3)
*After Phases 0–2 land, re-run `AS-20` baseline metrics and inspect real `weft`, `warp`, `sql-wire`, `redis`, `s3`, `rhift`, `veyl` code. Approve Phase 3 items individually only where remaining friction still justifies language-level cost under F1–F8.*

---

### Phase 3 — Gated Language Changes (All Require Explicit Design Decision Unless Noted)

#### `AS-03a` — Retire Experimental `gen fn` and `yield`
- **Stage:** Implementation. **Status:** **Implemented and verified** (reopened `LD-030`; retired at parse time with clear `E0901` suggesting `Iterator` + `type Item = ...;`; `yield` identifier & shared `async` coroutine machinery preserved; `features.toml` `status = "removed"`; `test_as03_dead_surface.py` 3/3 + `features-inventory` CTest pass). **Approval:** Design Decision.
- **Paths:** `src/{parser.cpp,checker.cpp,async_transform.cpp,lowering/async.cpp}`, `features.toml`, `docs/`.
- **Dependencies:** `AS-01`, Decision Checkpoint.
- **Change:** Remove `gen fn`/`yield` parsing, checking, `E0209` `frame_loans()` generator fork (`async_transform.cpp:1267`), and `f.generator`/`yield_binding` lowering while keeping all shared `async` coroutine machinery intact. Document `Iterator` (`type Item = ...;` + `next`) replacement.
- **Compat / Tests / Rollback:** Breaks experimental feature only (0/0 real uses). Negative parse tests for `gen fn`/`yield`; full `async` & `Iterator` suites; F4 check. Single atomic commit for clean revert.

#### `AS-03b` — Remove Unsupported `@layout::cb_element`
- **Stage:** Implementation. **Status:** **Implemented and verified** (removed from `src/annotations.cpp` capabilities; `src/parser.cpp` emits clear `E0801`; `test_compiler.py` & `features-inventory` pass). **Approval:** Independent.
- **Paths:** `src/{annotations.cpp,parser.cpp}`, `docs/architecture/lang-review/07-concept-inventory-docs-diagnostics.md`, `tests/`.
- **Dependencies:** `AS-01`.
- **Change:** Remove dead `@layout::cb_element` entry (`annotations.cpp:110`, effective mask `0`) from `agnic capabilities` JSON while preserving a clear diagnostic if written; verify `gen_features.py` and editor/LSP tables.
- **Compat / Tests / Rollback:** Zero impact (already rejected `E0901`, 0/0 uses). Negative diagnostic test + `features-inventory` CTest.

#### `AS-03c` — Prototype `match` Arm Guard Removal
- **Stage:** Audit → Decision. **Status:** **Retained after audit** (3 `E0313` guard safety sites; ordered fallthrough & single scrutinee eval justify retention; no compiler edits). **Approval:** Design Decision.
- **Paths:** `src/{parser.cpp,checker.cpp,lowering/expressions.cpp}`, `tests/`.
- **Dependencies:** Decision Checkpoint.
- **Change:** Prototype removing `pattern if cond =>` **only** if an equally clear idiom exists for ordered overlapping arms with shared bindings, single scrutinee evaluation, `E0313` no-move safety, and non-exhaustiveness. **Retain guards if the replacement is substantially worse.**
- **Tests / Perf / Rollback:** Test ordered overlapping guards, or-pattern shared bindings, fallthrough cleanup flags, exhaustiveness. Discard prototype if expressiveness regresses.

#### `AS-03d` — Investigate Runtime `reflect c struct` / `bind-c` Alternatives
- **Stage:** Audit → Decision. **Status:** **Retained after audit** (actively used by `std::dylib` table loading; no compiler edits). **Approval:** Design Decision.
- **Paths:** `src/{parser.cpp,checker.cpp,bind_c/bind_c.cpp}`, `stdlib/std/dylib.agni`, `tests/`.
- **Dependencies:** Decision Checkpoint.
- **Change:** Compare (a) retaining `reflect c struct`, (b) dedicated `@meta::reflect` annotation, and (c) explicit library descriptors for `Library.load_table<T>`/`resolve_table<T>` (`E0872`). Keep `@meta::fields("all")` private-field visibility strictly independent. Account for `bind-c --dylib-table` regeneration and runtime descriptor compatibility.
- **Tests / Rollback:** `bind-c` `--dylib-table` + `std::dylib` hot-reload tests; keep `reflect c struct` if migration cost exceeds small parser savings.

#### `AS-09` — Investigate `consume self` vs Safe Whole-Value Destructuring
- **Stage:** Audit → Decision. **Status:** **Retained after audit** (3 stdlib sites; blanket `forget`/`Uninit` rejected; no compiler edits). **Approval:** Design Decision.
- **Paths:** `stdlib/std/any.agni`, `tests/test_l7_8_l7_11_ldx4.py`, `src/{parser.cpp,checker.cpp,borrowing.cpp}`.
- **Dependencies:** Decision Checkpoint.
- **Change:** Test whether safe struct destructuring `let Self { .. } = move self;` (`Spec:609`) covers every safe `consume self` contract: outer `drop fn` skipped, remaining owned fields dropped exactly once in reverse order, linear field consumption enforced (`E0208`), live loans rejected (`E0202`), defining-module restriction, success and early-error paths, partial field moves before consumption, and **zero new `unsafe`** for safe callers. **Keep `consume self` if any semantic mismatch exists** (even with identical codegen).
- **Tests / Rollback:** Full matrix from `test_l7_8_l7_11_ldx4.py:147-306` under `--sanitize=address` and `--trace-resources`.

#### `AS-11` — Preserve `params` Variadic Keyword, Documentation & Regression Coverage
- **Stage:** Preservation, Documentation & Testing. **Status:** **Retained by decision & verified** (55 baseline declarations, 64 at the RC and in the local candidate; documented in `docs/manual/11-arrays-views.md`; `tests/test_as11_params_regression.py` 4/4 pass including zero heap alloc in emitted LLVM IR, `E0124`, async retention, `agni fmt --check`). **Approval:** User Decision (retirement reversed).
- **Paths:** `stdlib/std/sql/{conn,async_sql,pool}.agni`, `src/{checker.cpp,formatter.cpp,lsp.cpp}`, `docs/manual/11-arrays-views.md`, `tests/`.
- **Dependencies:** `AS-01`.
- **Change:** Retain `params` permanently across all **55 baseline** `std::sql` declarations (25 `conn.agni`, 24 `async_sql.agni`, 6 `pool.agni`; 56th match was a doc comment at `conn.agni:259`) and `*_args` methods. Document `params` clearly in `docs/manual/11-arrays-views.md` (including heterogeneous `Slice<&SqlEncode>`, empty untyped calls, LIFO cleanup, async retention, zero heap allocation). Audit and fill regression test coverage for `params_arguments` / `params_pack`, incremental signature fingerprints, diagnostics (`E0124`), formatter, and LSP signature help.
- **Tests / Perf / Rollback:** 0/1/multi args, heterogeneous SQL `&SqlEncode`, prebuilt `Slice<T>`, `&arr`, untyped empty call error, non-`Copy` LIFO cleanup, illegal escape (`E0204`), async retention across `await`, and zero heap allocation for the stack pack.

#### `AS-12` — Experimental Private `ref` Aggregate Inference
- **Stage:** Audit. **Status:** **Retained explicit / deferred** (no compiler edits). **Approval:** Design Decision.
- **Paths:** `src/{checker.cpp,borrowing.cpp}`.
- **Dependencies:** Decision Checkpoint.
- **Change:** Prototype omitting `ref` on non-`pub` `struct`/`enum` while keeping `pub ref struct`/`pub ref enum` strictly explicit (IPR preserved).
- **Tests / Perf / Rollback:** F4 `<=1%` edit / `<=5%` borrow budget; public-boundary `E0207`, illegal escape `E0204`, clean-vs-incremental agreement. Discard if `pub` promotion diagnostics confuse users.

#### `AS-13` — Evaluate Folding `@task::not_across_await` & `@task::fixed` Into Sealed Capabilities
- **Stage:** Audit. **Status:** **Retained / deferred** (5 stdlib sites total; no compiler edits). **Approval:** Design Decision.
- **Paths:** `src/{annotations.cpp,async_transform.cpp,pinning.cpp,capability_graph.cpp}`, `stdlib/std/{sync,task}/`.
- **Dependencies:** Decision Checkpoint.
- **Change:** Proceed only if expressing `not_across_await` and `fixed` via sealed capability contracts demonstrably simplifies compiler code without slowing SCC derivation (`capabilities/p06` diamond test). Keep `@task::local`/`@task::no_share` on `async fn`.

#### `AS-14` — Evaluate `defer await` Against Async Cancellation Requirements
- **Stage:** Audit. **Status:** **Retained / deferred** (no compiler edits). **Approval:** Design Decision.
- **Paths:** `src/{async_transform.cpp,lowering/statements.cpp,lowering/async.cpp}`, `docs/Agni_Language_Spec.md`.
- **Dependencies:** Decision Checkpoint, async adoption in `weft`/`sql-wire`/`spool`.
- **Change:** Test real async cleanup/cancellation scenarios (grace periods, abrupt frame drop fallback, rollback) in `weft`/`sql-wire`/`spool`. Remove `defer await` only if explicit async guards/scopes handle cancellation cleanly without hidden complexity; keep sync `defer` unconditionally.

#### `AS-15` — Evaluate Written Receiver Views `.{...}` Against Two-Package Disjoint Borrows
- **Stage:** Audit. **Status:** **Retained / deferred** (no compiler edits). **Approval:** Design Decision.
- **Paths:** `src/{parser.cpp,borrowing.cpp,lint.cpp,summary.cpp}`.
- **Dependencies:** Decision Checkpoint, `vortex-crux` `L11.4` migration (helpful evidence, not sole criterion).
- **Change:** Evaluate real two-package disjoint-borrow scenarios (e.g., ECS/world types crossing package boundaries). Keep `L-OWN.8` package-scoped inference regardless; remove written `.{...}` only if struct splitting / field-ref APIs cleanly cover cross-package disjoint borrows.

#### `AS-16` — Prototype Field-Move Shorthand (`Foo { move a, move b }`)
- **Stage:** Audit. **Status:** **Deferred** (no compiler edits). **Approval:** Design Decision.
- **Paths:** `src/{parser.cpp,formatter.cpp}`.
- **Dependencies:** Decision Checkpoint.
- **Change:** Prototype additive shorthand `Foo { move a }` → `Foo { a: move a }` (keeping `move` 100% explicit) only if post-cleanup `vortex`/package code still shows substantial `field: move field` friction. Reject if it complicates parser/formatter for marginal gain.

#### `AS-19` — Audit Implicit Behavior & Instrument Resolved `Deref` Hops
- **Stage:** Investigation. **Status:** **Retained by decision & Verified** (full source-cited compile-time vs runtime matrix completed; 0 `Deref`/`DerefMut` impls in 25 packages & `vortex-crux`, 7 in `stdlib`; isolated `wt_02e3c7267` `try_deref_step` instrumentation after synthetic `main::Box1` positive control measured **0** resolved `Deref` hops across `stdlib` Windows-target build and 25/25 `clynx-packages` `agni check` runs; `max_deref_steps = 8` retained). **Approval:** Design Decision (if changing `Deref` cap).
- **Paths:** `src/{checker.cpp,lowering/}`.
- **Dependencies:** `AS-01`, Decision Checkpoint.
- **Change:** Catalog every implicit mechanism (`Deref`/`DerefMut` 8-step cap, unbounded built-in ref deref, reborrows, view coercions `&String`→`StringView`/`&ArrayList`→`Slice`, `ops::*` calls, lazy `IndexMut`/`DerefMut`, fat-pointer interface coercions, 1-hop `wraps`, `move_return_value`, closure capture inference, generic inference, `..` default field evaluation), separating compile-time-only inference from runtime code execution/allocation/locking/dispatch/failure. Instrument compiler to measure actual resolved `Deref` hop counts across `stdlib` + 25 packages before deciding whether to cap user `Deref` at 1 hop (breaking change requiring shadowing, guard, capture, callable, and mutable-field tests).

---

### Phase 4 — Verify & Maintain

#### `AS-20` (Execution) & Full Ecosystem Validation
- Run full 25-package + `stdlib` + migrated `vortex-crux` check/test/lint/benchmark suite; compare `AS-20` before/after simplicity, safety, compile-speed, and runtime metrics.

#### `AS-21` — Formalize Lightweight F1–F8 Complexity Review Gate
- **Stage:** Process/Docs. **Status:** **Implemented and verified** (6-point F1–F8 checklist integrated into `docs/Agni_Language_Spec.md` §1 and `CLAUDE.md`). **Approval:** Independent.
- **Paths:** `docs/Agni_Language_Spec.md` (cross-reference existing §1 F1–F8), `CLAUDE.md`.
- **Dependencies:** `AS-02`.
- **Change:** Standardize a 1-page PR/RFC checklist built directly on existing F1–F8 (no second competing governance process): demand evidence, simpler alternatives rejected, interactions with existing rules, observable runtime cost, compiler/incremental work, diagnostics/fix-its, migration plan, and what existing complexity can be removed in exchange.

---

## 3. Package-by-Package Impact Table (All 25 Packages + Vortex)

The table captures the original migration workload. In the local Windows x64 follow-up all 25 roots and 18 nested projects passed check, lint and test commands. Eleven nested projects had no tests. The roots ran 217 units and 124 programs. Nested projects ran 7 units and 9 programs. The lock policy covers 42 tracked locks and intentionally excludes `seam/examples/notes_app`. See the [review](agni-simplification-review.md) for residual diagnostics, SQL coverage and platform limits. Vortex remains separate.

| Package | Orig State (`AS-01`) | Prep Warns (`AS-05`) | `W0930` (`AS-05`) | `AS-06` SQL / Slice | `AS-08` `StringView` | `AS-07`/`AS-11`/`AS-18` | Work Required |
|---|---|---:|---:|---|---|---|---|
| `cord` | Stale lockfile | 59 | 0 | Minor | Med (33 `Text`) | None | Refresh lockfile, lint sweep, `StringView` |
| `http-conditional` | Pass (2 warns) | 2 | 0 | None | None | None | **Minimal** (2 `W0925` review items only) |
| `http3` | Stale lockfile | 66 | 0 | None | None | None | Refresh lockfile, `agni fix` (61 `W0938`) |
| `jobs` | Pass (0 warns) | **0** | 0 | None | None | None | **No work required** |
| `knot` | Stale lockfile | **0** | 0 | None | None | None | Lockfile refresh only (**0** lint work) |
| `loom` | Stale lockfile | **0** | 0 | None | Med (41 `Text`) | None | Lockfile refresh + `StringView` |
| `quic` | Pass (57 warns) | 57 | 0 | None | None | None | `agni fix` (45 `W0938`, 4 `W0933`) |
| `redis` | Pass (105 warns) | 105 | 0 | None | **High** (60 fns: 44 `client.agni`, 39 `RedisClient`) | None | `agni fix` + prime `AS-08` target |
| `rhift` | Stale lockfile | **3,964** | 0 | Slice dupes | None | `AS-07` empty slice | Lockfile + large lint sweep (723 `W0938`, 224 `W0928` err, `W0932`); protect `distinct`/`linear`/`{..}` |
| `s3` | Pass (27 warns) | 27 | 2 | None | **High** (80 `Text`/46 fns) | None | `agni fix` + prime `AS-08` (`S3Config.custom`: 0 caller edits) |
| `seam` | **Absent lockfile** | 354 | 9 | None | None | None | Prepare deps, `agni fix` + audit 9 `W0930` |
| `skein` | Pass (80 warns) | 80 | 0 | None | Med (32 `Text`) | None | `agni fix` + triage 34 `W0928` err + `StringView` |
| `smtp` | Pass (23 warns) | 23 | 0 | None | Low (25 `Text`) | None | `agni fix` + `StringView` |
| `spool` | **Absent lockfile** | 44 | 0 | SQL `exec` | High (72 `Text`) | None | Prepare deps, align with `AS-06`/`AS-08` |
| `sql-odbc` | Pass (37 warns) | 37 | 0 | SQL `exec` | Low (5 `Text`) | None | `agni fix` + align with `AS-06` |
| `sql-sqlite` | Pass (51 warns) | 51 | 0 | SQL `exec` | None | None | `agni fix` + align with `AS-06` |
| `sql-table` | Pass (1 warn) | 1 | 0 | SQL `exec` | Med (27 `Text`) | None | 1 `W0928` err triage + `StringView` |
| `sql-wire` | Pass (553 warns) | **553** | 0 | SQL `exec` | Low (10 `Text`) | **`AS-18`** (94+21+8 `end_call`) | Large lint sweep + scoped `defer` cleanup (`AS-18`) |
| `syn` | Pass (50 warns) | 50 | 4 | None | None | None | `agni fix` + audit 4 `W0930` |
| `tally` | Pass (21 warns) | 21 | 4 | None | Med (31 `Text`) | None | `agni fix` + audit 4 `W0930` + `StringView` |
| `validate` | Pass (0 warns) | **0** | 0 | None | None | None | **No work required** |
| `veyl` | Stale lockfile | **2,898** | 0 | None | None | None | Lockfile + large lint sweep (401 `W0938`, 527 `W0928` err); protect `=>`, `linear`, `{..}` |
| `warp` | Stale lockfile | **0** | 0 | **High** (SQL) | Med (48 `Text`) | `AS-07` empty slice | Lockfile refresh, align `AS-06`, keep 2 `defer`s |
| `weft` | Stale lockfile | **1,451** | **174** | None | None | None | Lockfile + largest `W0930` audit (174) + 216 `W0933` + 282 `W0938` |
| `yaml` | Pass (63 warns) | 63 | 0 | None | Low (11 `Text`) | None | `agni fix` + `StringView` |
| **`vortex-crux`** | Older `.cx` pin (`L11.4`) | — | — | Slice dupes | None | `AS-07` empty slice | Upgrade pin to current `agnic`, migrate `.cx`→`.agni`, `W0939` (1,945 return-move candidates); informs `AS-15` |

---

## 4. Evidence-Based Stopping Criteria & Reopening Conditions

**Stop simplifying the language** when all four conditions hold simultaneously:
1. **Representative tasks are measurably simpler:** `AS-20` everyday programs show reduced annotation/boilerplate noise after Phases 0–2 (`AS-04`, `AS-05`, `AS-06`, `AS-07`, `AS-08`, `AS-18`), with 0 `W0930`/`W0933`/`W0938` warnings across `stdlib` and all 25 packages.
2. **Safety & performance gates pass:** All matched A/B builds (daemon & `--no-daemon`, `O0` & `O2`) meet or beat `AS-01` baselines within F4 bounds (`<=1%` edit, `<=5%` borrow) with zero safety/ABI/sanitizer regressions and verified `--verify-incremental` agreement.
3. **Remaining proposals shift more complexity than they remove:** Every remaining candidate either duplicates a working safe form (`AS-09`, `AS-03c`), breaks C ABI / safety contracts (`distinct`, `c enum`, `linear`), or pushes boilerplate/unsafe/hidden cost onto callers (`fails`, `=>`, `..`, `L10.5` async borrowing).
4. **Governance is active (`AS-21`):** New language/stdlib proposals pass F1–F8 before landing.

**Resolved decisions (closed — not reopened):**
- `AS-11` (`params`), `UQ-01` (explicit `<ref T>`), `UQ-02` (`discard`), `UQ-03` (`new T` / `try new T` / `new fn`): **Retained by decision**; no retirement track remains.

**Conditions that reopen deferred items:**
- `AS-14` (`defer await`) / `AS-15` (written `.{...}`): Reopen if 6 months post-migration usage remains 0 AND concrete cancellation / two-package disjoint-borrow audits confirm library/struct alternatives are sufficient.

---

## 5. Historical RC report (2026-12-16)

Commit pairs: `cairn` `92656fe4305f9be433d6fb9178cf82942622f32f` → `02e3c7267edaf57a511a6e7f9106d928346ecf3c` + RC working tree; `clynx-packages` `1ddbcbfe9b8a35734648805dc3492ed06f7ef9c6` + RC working tree; `vortex-crux` `902e52f9424b0d59de75c4823760e78db64365d8` (untouched).

| ID | Final RC Outcome | Evidence / Notes |
|---|---|---|
| `AS-01` | **Verified** / **Inconclusive** (3-way everyday wall loop) | 3-way `incremental` + `paired_idiomatic` + 25/25 `rc_final_everyday_verify` in [matched_ab_rc.json](../../benchmarks/everyday/matched_ab_rc.json); 43/43 manifests pass; full 3-way `everyday_common_source` timing loop cancelled per user directive. |
| `AS-02` | **Verified** | Spec/manual/migration synced; `gen_{features,diagnostic_index,std_index}.py --check`, `check_doc_links.py`, `manual-site` (9/9), `manual-doctest-*` (5/5), `doc-examples-std` (1/1), migration snippets (4/4) pass. |
| `AS-03a`, `AS-03b` | **Verified** | Retired `gen fn`/`yield` (`E0901` → `Iterator`) and `@layout::cb_element` (`E0801`); `as03-dead-surface` & `features-inventory` pass. |
| `AS-03c`, `AS-03d`, `AS-09`, `AS-12`–`AS-16` | **Retained by decision** | Audited and retained/deferred with zero breaking compiler removals. |
| `AS-04` | **Verified** | `W0928`/`W0938`/`W0939` (`$` capture root excluded) + `agni fix --code`/`--test`; `as04-lint-and-fix` & `lc4-safety-lint` pass. |
| `AS-05` | **Verified** (`seam` `W0930`: **Blocked**) | `stdlib/std/atomic.agni:70` fixed; 184/193 `W0930` removed; `seam` 9 `W0930` retained (`macos-arm64` `E0110` blocks cross-target proof). |
| `AS-06` | **Verified** | 19 free fns & `std::sql` `*_sv` removed (no shims); 29 dead private helpers removed from `async_sql.agni`; 43/43 package manifests pass. |
| `AS-07` | **Verified** | `@runtime::lang_item("slice_empty")` + `StaticEmptySlice` (`SharedReference && slice()`); `as07-empty-slice` passes. |
| `AS-08` | **Verified** | 36 stdlib + ~348 package fns → `StringView`; `06_unicode_text` `-3` instances (`-512 B` `O0`, `-1,536 B` `O2`). |
| `AS-10`, `AS-17` | **Verified** | `std_snapshot` active; `AS-17` host-contention reproduced (`windows-debug-link.md` affinity cap preserved). |
| `AS-11` | **Retained by decision** & **Verified** | 55 baseline `std::sql` `params` declarations, 64 at RC, documented in `11-arrays-views.md`, `as11-params-regression` passes (zero heap alloc in IR). |
| `AS-18` | **Verified** (mock) / **Blocked** (live DB) | `sql-wire` `8/8` unit (`FakePgStream` + `fake_wait_hook` traces) + `2/2` program pass; no live PG/MySQL/MSSQL server. |
| `AS-19` | **Retained by decision** & **Verified** | `max_deref_steps = 8` retained; instrumented `02e3c7267` `try_deref_step` measured **0** resolved hops across `stdlib` & 25 packages. |
| `AS-20` | **Verified** / **Inconclusive** (3-way everyday wall loop) | 25/25 `rc_final` verify-only (`sum_build=10,560.5ms`, `median_bin=312,832 B`), `--verify-incremental` 10/10 (`O0`/`O2`); 3-way everyday wall loop cancelled per user directive. |
| `AS-21` | **Verified** | 6-point F1–F8 checklist active in `docs/Agni_Language_Spec.md` §1 and `CLAUDE.md`. |

The original recommendation to tag the RC is superseded by the following assessment.

## 6. Local candidate and release decision (historical)

**Hold both releases.** The design decisions stand. The verification work remains open. The historical matrix above records the original claims, including the AS-06 result that missed active consumers.

| Work | Disposition | Basis |
|---|---|---|
| AS-01, AS-10, AS-17, AS-20 | Open | Release builds and focused incremental comparisons exist. 25/25 everyday outputs matched. F4 parity, borrow-heavy cost and representative runtime measurements remain unverified. The cancelled common-source loop remains excluded. |
| AS-02 | Partial | Corrected SQL migration and compile-checked example. Manual and index checks must remain part of release verification. |
| AS-03a, AS-03b, AS-04, AS-07 | Targeted checks passed | Dead-surface, lint/fix and empty-slice tests ran. No new removals. |
| AS-03c, AS-03d, AS-09, AS-12, AS-13, AS-16 | Decision retained | Keep match guards, reflection for bindings, receiver ownership and existing type, capability and field-move rules. |
| AS-05 | Open | Nine Seam assertions removed with isolated proofs. Nested Rhift and stdlib diagnostics remain. Full macOS graphs still fail. |
| AS-06 | Windows consumers verified | Migrated 147 calls. Built six benchmarks, 13 fixture programs and four embedded LocalDB programs. Remote and SQLite results are recorded in the review. Cross-platform coverage remains open. |
| AS-08 | Migration retained | Preserve the historical Unicode measurements. Current runtime parity remains unverified. |
| AS-11, UQ-01, UQ-02, UQ-03 | Decisions complete | Keep typed `params`, explicit generic `ref`, `discard` and allocation syntax. AS-11 regression test passed. |
| AS-14, AS-15 | Deferred | Preserve the six-month reopening conditions in section 4. |
| AS-18 | Traces and live cases passed | Release connection layout reduced by 48 bytes. No release trace callbacks. Runtime cost beyond layout remains open. |
| AS-19 | Decision retained | Earlier instrumentation remains historical. No change to the dereference limit. |
| AS-21 | Active | Continue the F1–F8 review for every proposed feature. |

### Stopping criteria

1. **Open.** Output checks pass, but the zero-warning condition fails for stdlib and nested projects.
2. **Open.** The matched performance, ABI, sanitizer and multi-platform gates lack a complete passing run. A focused timing result cannot establish full F4 compliance.
3. **Satisfied by the existing design review.** The retained features and deferrals still have the documented safety, interoperability or usability reasons.
4. **Satisfied for governance.** The spec and contributor checklist retain the F1–F8 gate.

The [independent review](agni-simplification-review.md) records the evidence and supersedes the earlier release approval.

## 7. Stabilization decision on 16 December 2026

**Hold both releases.** The current review covers local changes on Agni `47315adec` and agni-packages `942f1a165`. Sections 5 and 6 preserve the earlier decisions and their evidence. [Section 10 of the independent review](agni-simplification-review.md) gives the v17 results with pkg15. Section 9 preserves the intermediate findings. Keep the accepted language design. The remaining work concerns verification, implementation defects and platform support.

| Item | Decision and evidence |
|---|---|
| AS-01 | Release compilers and library inputs identified separately. Keep the cancelled common-source sweep excluded. The focused comparisons do not close F4. |
| AS-02 | Use the [migration guide](../migration/language.md), current spec and generated std index. SQL examples distinguish slices from typed trailing arguments. |
| AS-03a | Keep generator syntax retired. Retain the diagnostic and correct indexing of `yield`. |
| AS-03b | Keep `@layout::cb_element` retired and require its dedicated diagnostic. |
| AS-03c | Retain match guards. Expanding them into nested branches shifts fallthrough logic to callers. |
| AS-03d | Retain reflection for C bindings. Preserve C layout and binding coverage. |
| AS-04 | Keep per-code fixes, explicit test selection and the nested dependency boundary. A successful lint command can still report warnings. |
| AS-05 | Open. Seam’s nine redundant assertions were removed after structural checks. The Rhift C API still lacks the macOS backend needed to prove its registry assertion redundant on all targets. The standard-library warning union is 0 / 2 / 386 for W0930 / W0933 / W0938. The incomplete package union is 1 / 0 / 192. Fifteen cross-target graphs remain unresolved. |
| AS-06 | Keep the migration of 147 call sites and the database-independent build gate. Preserve intentional rejection tests. No compatibility layer. External Vortex consumers remain incompatible. |
| AS-07 | Preserve the sealed canonical empty slice and its shared-reference contract. |
| AS-08 | Keep the StringView migration. Use matched library experiments with a fixed compiler for runtime comparisons. |
| AS-09 | Retain receiver ownership and existing safe whole-value destructuring. |
| AS-10 | Corrected snapshot accounting, receiver metadata and concrete type recovery. V17 refreshes dependencies per candidate at lookup and clears stale states on a new graph. Preserve cold and warm check-to-build reuse and post-borrow verification. |
| AS-11 | Retain typed `params`. SQL declarations total 55 before the roadmap and 64 from the first implementation through this candidate. Preserve evaluation, cleanup, cancellation and allocator controls. |
| AS-12 | Keep explicit `ref` on aggregates. Private inference remains deferred. |
| AS-13 | Keep task capabilities and annotations under the existing safety rules. |
| AS-14 | Defer removal of `defer await`. Reopen only under section 4’s usage and cancellation criteria. |
| AS-15 | Defer changing written receiver views. Reopen only under section 4’s usage and two-package borrowing criteria. |
| AS-16 | Keep explicit field moves. No shorthand feature was added. |
| AS-17 | Public edits still require a fresh check of dependent bodies. Review link time and contention separately from compiler work counts. |
| AS-18 | Keep the corrected registration boundaries. All seven deterministic traces passed on both native test hosts. The separate driver suite passed 117 live cases with two SQLite skips. Production PgConn no longer stores test callbacks. |
| AS-19 | Keep the eight-step dereference limit and preserve the historic instrumentation results. |
| AS-20 | All 25 outputs agree. All 50 daemon comparisons matched clean builds. The one-body CPU ratio improved from 39.78× to 9.66× on Windows. Small edits, borrow-heavy checks and external consumers retain separate acceptance criteria. |
| AS-21 | Keep F1–F8 active for every new proposal. |
| UQ-01 | Retain explicit generic `ref` opt-in. |
| UQ-02 | Retain explicit `discard`. |
| UQ-03 | Retain `new T`, `try new T` and `new fn`. |

The [API cleanup review](agni-api-cleanup-review.md) and [phased roadmap](agni-api-cleanup-roadmap.md) cover future API and CLI decisions. Settle API-01, API-08 and API-10 before rewriting signatures and constructors. CLI-01 and CLI-02 remain independent. These proposals do not alter the accepted language or the stabilization criteria.

### Stopping criteria for this candidate

1. **Open.** The zero-warning requirement fails on both the standard library and nested projects. Cross-target resolution also fails for some projects.
2. **Open.** The evidence cannot certify every edit within 1% and every borrow workload within 5%. Linux still lacks an accepted counter baseline. The raw IR comparison and sanitizer checks remain open. Keep individual failures visible.
3. **Satisfied for design.** Existing features protect explicit ownership, borrowing, cancellation and ABI contracts. Deferred proposals still have concrete reopening conditions.
4. **Satisfied for governance.** The contributor checklist and language specification retain the complexity gate.

The four conditions must hold together. The design decisions are complete for this pass. The roadmap’s exit criteria and release sign-off remain open.
