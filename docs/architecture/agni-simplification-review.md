# Agni Independent Simplification Review

> Status — accepted. Reviewed at `7e6c7ffe9`.

> **Hold for verification.** The local candidate follows Agni `7e6c7ffe9` and packages `fa639cab`. Earlier counts and timing tables describe their named revisions. See the final section for the current decision.

> Historical decisions for Agni `0.5.0` RC (2026-12-16); approved decisions applied: keep `params` (`AS-11`), keep `<ref T>` (`UQ-01`), keep `discard` (`UQ-02`), keep `new T`/`try new T`/`new fn` (`UQ-03`), Phase 0 `AS-20` frozen baseline + Phase 4 + RC matched verification.
> Companion roadmap: [agni-simplification-roadmap.md](agni-simplification-roadmap.md).
> Prior review context: [language-simplicity-audit.md](language-simplicity-audit.md), [language-decision-ledger.md](language-decision-ledger.md), [language-simplification-roadmap.md](language-simplification-roadmap.md).

## 1. Executive Assessment

Agni is already much closer to its C-simplicity goal than its surface reputation suggests. Between 2026-12-11 and 2026-12-15, **105 of 109** items on the prior simplification roadmap landed (`L0.4` single C++ frontend, `L7.12` `pub(std)`/`inline` removal, `L-DX.1` `&mut -> &` coercion, `L-DX.2` implicit return moves, `L-OWN.7` `from` defaults, `L-OWN.8` package-scoped receiver views, `L7.3`/`L7.8` contextual closures, `L10.5` lifted `E0209` for `async fn`, `L7.7`/`L10.8` lazy `defer`/`defer await`, `LC1`–`LC8` capability unification).

Across **1.44 million LOC** of Agni/Crux code (`stdlib`, 25 first-party packages, and the older-pinned Vortex port), remaining complexity is **not** in Agni's ownership core (`T`, `own T`, `&T`, `&mut T`, no lifetime parameters). It concentrates in five verified areas:

1. **Unclaimed cleanup already supported by the compiler:** Across all 25 packages in an isolated prepared copy, `agni check --lint` emits **9,906** per-invocation warnings (**9,832** unique after deduplicating 74 cross-invocation duplicates; per-invocation `W0928` sums to **3,137** = **1,941** needless `discard` + **1,196** discarded error payloads; unique histogram includes `W0932` 2,961 missing `SAFETY` tags, `W0925` 1,772 lossy casts, `W0920` 947 C-style `for`, `W0933` 392 redundant `from`, `W0921` 212 redundant casts, `W0930` 193 redundant `impl unsafe` assertions — **174** in `weft` alone). In addition, **2,933** lexical return-move candidates exist in current Agni (`stdlib` + packages; **4,878** including older Vortex).
2. **Tooling & diagnostic gaps blocking safe cleanup:** `W0928` was overloaded in [src/lint.cpp](../../src/lint.cpp) for two distinct rules (discarded error payloads without fix vs needless `discard` with fix), and `agni fix` ([src/project_main.cpp](../../src/project_main.cpp)) lacked `--code` filtering and `--test` support — applying all `machine_applicable` fixes in `src/` at once while skipping `tests/` and leaving review-required warnings untouched.
3. **Standard-library & resource-management inconsistencies:** `std::sql` inverted `_sv` between sync (`conn.agni`: monomorphic `StringView` with `params`) and async (`async_sql.agni`: parameterless, with `AsyncStatement.exec_sv(self)` taking 0 args); `std::slice` and `ArrayList` carried **18 equivalent** plus **1 adaptable** (`slice::find` `T` vs `&T`) free-fn/method pairs; `sql-wire/src/pg/conn.agni` repeated **94** manual `self.end_call()` sites; and read-only `<ref T: Text>` generics (`s3`, `redis` [60 package-wide / 44 in `client.agni` / 39 on `RedisClient`], `stdlib`) complicated signatures despite existing contextual `&String` / `&mut String` → `StringView` coercions (`src/checker.cpp:18969-19005`) and 8/8 `S3Config.custom` calls passing `StringView`/literals.
4. **Build & incremental performance investigations needed:** In our historical `bench_app` build, a 1-line private edit took **1,662 ms** wall time (**970 ms** linking vs **4.7 ms** codegen) and recorded `std_snapshot_hit = 0` with 99 stdlib bodies checked — both require root-cause investigation (`AS-10`, `AS-17`) rather than speculative language changes.
5. **Unused language surface & spec drift:** Zero-use constructs (`gen fn`/`yield`, dead `@layout::cb_element`, `match` arm guards), `bind-c`-only `reflect c struct`, and 8 verified contradictions between `Crux_Language_Spec.md`, `docs/manual/`, and `agnic`. (`params` — **55** `std::sql` declarations — is **retained by decision** under `AS-11`.)

**Core recommendation:** Protect Agni's defining safety and C-ABI pillars (`distinct`, `c struct`/`c enum`/`c union`/`c opaque`, `linear` resources, `fails`/`Result`, `if let`, `..` struct defaults, `=>` expression bodies, `Fn`/`FnMut`/`FnOnce`, `L10.4`/`L10.5` async borrowing, associated types + `own I`, bounded `@meta` + `const for`, and by user decision: `params` [`AS-11`], explicit `<ref T>` [`UQ-01`], `discard` [`UQ-02`], and `new T`/`try new T`/`new fn` [`UQ-03`]). Establish matching baselines first (`AS-01`, `AS-02`, `AS-10`, `AS-17`, and Phase 0 frozen `AS-20`), adopt existing compiler improvements and resource-cleanup patterns (`AS-04`, `AS-05`, `AS-18`), consolidate stdlib/package APIs (`AS-06`–`AS-08`), and **then** reassess gated Phase 3 items (`AS-03a`–`d`, `AS-09`, `AS-12`–`AS-16`, `AS-19`) against real simplified programs.

---

## 2. Revision Findings Table (Independent Verification Audit)

Status labels: **Confirmed**, **Corrected**, **Partially supported**, **Unverified**, **Superseded**.

| # | Original Claim | Verdict | Evidence (Source / Compiler / Measurement) | Corrected Conclusion | Confidence | Roadmap IDs |
|---|---|---|---|---|---|---|
| F1 | 14/25 packages passed, 11/25 failed `PKG0007` | **Corrected** | Compiler run on all 25 unmodified packages (`agni 0.4.1-prototype`): **15 passed** (`ec=0`, 1,070 warnings, 1,070 dedup), **10 failed** (`ec=1`, `PKG0007`: 8 stale lockfiles + 2 unprepared absent lockfiles `seam`, `spool`). | Report exact 15/10 original state and separate 25/25 prepared scratch baseline (9,906 per-inv / 9,832 dedup warnings). | High | `AS-01`, `AS-05` |
| F2 | 454 `W0928` warnings are all needless `discard` and removable via `agni fix` | **Corrected** | [src/lint.cpp](../../src/lint.cpp) (`:1174-1264`) overloaded `W0928`: discarded error arm (`fixes: []`) vs `check_needless_discard` (`applicability: "machine_applicable"`). Original 15 pkgs: 318 needless + 136 discarded-error. Prepared 25 pkgs (per-invocation sum): **1,941 needless + 1,196 discarded-error** (3,137 total). In `s3`, 14/22 machine-applicable fixes lived in `tests/s3_loopback.agni`, so `agni fix` without `--test` touched only 8/27 warnings (`redis`: 12/105). | Split `check_needless_discard` onto `W0938` (`AS-04`), add `W0939` (`return move`), add `agni fix --code` & `--test`, and report machine-applicable fix counts directly from JSON `fixes[]` (never infer from code alone). | High | `AS-04`, `AS-05` |
| F3 | 4,352 redundant return moves ("cuts ~5,000+ lines") | **Corrected** | Lexical scan including `return err(move e)` and excluding non-return `ok(move ...)` (`stdlib`: 849 [excl 32], `pkg_src`: 1,917 [excl 38], `pkg_test`: 134, `pkg_ex`: 33; older `vortex`: 1,945). Total: **2,933** current Agni (**4,878** w/ Vortex). Edits delete `move ` in-place (0 lines removed). | Report lexical candidates separately from compiler-verified `return_move_place` eligibility (`checker.cpp:22642-22684`); state token edits, not line deletions. | High | `AS-04`, `AS-05` |
| F4 | 74/101 `weft/src` `impl unsafe` assertions redundant (manual estimate) | **Superseded** | Prepared-tree `agni check --lint` on `weft` emitted **174 compiler-verified `W0930`** individual assertions (193 dedup across all 25 pkgs: `weft` 174, `seam` 9, `syn` 4, `tally` 4, `s3` 2). | Replace manual estimate with compiler-verified `W0930` assertion counts; still require cross-target (`windows-x64`, `linux-x64`, `macos-arm64`) verification. | High | `AS-05` |
| F5 | Inventory `pkg_gen` had 23 files but `c struct/enum/union/opaque` showed 30 files; `from self` > `from` | **Corrected** | Combined row summed distinct file counts across 4 sub-constructs; `from self` regex matched struct-field `from self;` while `from` matched fn headers only. | Split `c struct`, `c enum`, `c union`, `c opaque` into 4 separate rows (all <=23 files in `pkg_gen`); separate fn-header `from` from field `from`. | High | Inventory |
| F6 | Replace `consume self` with `mem::forget` / `Uninit` (`AS-09`) | **Corrected** | `tests/test_l7_8_l7_11_ldx4.py:147-306` + `stdlib/std/memory/core.agni:71-73, 139-174`: `consume self` skips outer `drop fn` while remaining owned fields still drop once and linear fields must be consumed. `memory::forget` leaks all fields and rejects `linear T`; `Uninit` leaks fields. Safe destructuring `let Self { .. } = move self;` (`Spec:609`) matches safe drop/linear semantics. | Reject blanket `forget`/`Uninit` replacement. Reopen `AS-09` as an investigation comparing `consume self` vs safe destructuring; keep `consume self` unless full semantic equivalence is proven. | High | `AS-09` |
| F7 | Ordinary `defer` runs on panic | **Corrected** | `Crux_Language_Spec.md:581, 610, 642` + `runtime/panic.c:280-292, 395-442`: panics unconditionally abort (`abort()` / `_exit(3)`), zero unwinding. Neither `defer` nor destructors run on panic. | Document exact exit semantics: sync `defer` runs on block end, `return`, `break`, `continue`, failing `try`; `defer await` also runs shielded on cancellation; neither runs on panic/abort. | High | `AS-14`, `AS-18` |
| F8 | 19 exact free-fn / method duplicates in `std::slice` & `ArrayList` | **Partially supported** | Source audit of all 19 pairs: **18 are exact equivalents** (`ArrayList` 2 + `std::slice` 16), **1 is adaptable** (`slice::find(view, value: T)` takes by value vs `Slice.find(self, value: &T)` by borrow `&T`). | Classify 18 Equivalent, 1 Adaptable (`slice::find(v, x)` → `v.find(&x)`), 0 Intentionally Distinct. | High | `AS-06` |
| F9 | `ArrayList.new()` in Vortex allocates a throwaway buffer | **Corrected** | `stdlib/std/collection/array_list.agni:72-89`: `ArrayList.new()` sets `ptr = dangling<T>()`, `count = 0`, `room = 0` — **zero heap allocation**. | Describe as a zero-allocation ergonomic workaround, not a heap allocation. Compare `Slice<T>.empty()` vs contextual `&[]`; do not standardize two new spellings without clear benefit. | High | `AS-07` |
| F10 | `S3Config.custom` causes $k^4$ instantiation blowup in practice | **Partially supported** | $k^4$ is a theoretical upper bound; all **8/8** concrete calls in `packages/s3/` pass `StringView`/literals (`config.agni:184, 261`, `s3_loopback.agni:862`, `sigv4_vectors.agni:182-198`) — 0 calls pass `String`/`&String`. | Frame `S3Config.custom` as readability/signature complexity with zero caller churn to convert to `StringView`; measure actual instantiation savings via `--timings` rather than asserting $k^4$ blowup. | High | `AS-08` |
| F11 | `std_snapshot_hit = 0` proves cache-key mismatch costing ~155 ms | **Corrected** | `src/main.cpp:2055-2090, 2441-2510` + `src/std_snapshot.cpp:5734-6175`: `155.1 ms` is the entire `resolve_and_typecheck` stage; `std_snapshot_hit = 1` is set only when `std_hydrated_units > 0` (can be `0` if root imports 0 std units directly, or `decl_only_std`, or fallback). | Rename `AS-10` to an investigation of redundant stdlib checking & snapshot reuse; do not assert 155 ms savings or cache-key mismatch before tracing. | High | `AS-10` |
| F12 | Zero implicit `Deref` chains (from regex scan) | **Corrected** | `src/checker.cpp:23740`: `static constexpr size_t max_deref_steps = 8` across 7 bounded lookup sites; regex cannot count resolved implicit hops. | Mark resolved hop distribution **Unverified** (compiler instrumentation needed); treat any 1-step cap as a potentially breaking language change (`AS-19`). | High | `AS-19` |
| F13 | `AS-03` bundled 4 removals as "zero migration cost" | **Corrected** | `bind_c.cpp:76, 588-597` emits `reflect c struct` for `std::dylib` tables; `match` guards perform ordered fallthrough (`expressions.cpp:2468-2538, 3038-3060`) not trivially replaced by inner `if`; `Iterator` requires `type Item = ...;` (`std/iter.agni:12-15`). | Split into 4 independent items (`AS-03a`–`AS-03d`) with separate proofs, prototypes, and rollback plans. | High | `AS-03a`–`d` |
| F14 | `std::sql` sync vs async `exec`/`exec_sv` inversion & overloading | **Confirmed + Expanded** | Sync `_sv` = monomorphic `StringView` + `params`; async `_sv` = parameterless (`AsyncStatement.exec_sv(self)` takes 0 args!) with **identical** `start_execute` protocol. Agni **forbids method overloading** (`Spec:166`). | Propose one non-overloaded vocabulary across `Connection`, `Tx`, `Savepoint`, `Statement`, `PooledConn`, `Async*`, and `SqlExecutor` with deprecation shims. | High | `AS-06` |

---

## 3. Repository Provenance & Measurement Baselines

### 3.1 Checkouts & Toolchain State (2026-12-15)

| Repo | Path | Branch | Revision | Dirty | Notes |
|---|---|---|---|---|---|
| Agni compiler & stdlib | `C:\repos\cairn` | `main` | `79ca0f8c79c8967072efbacc3b8c2cefe3f2c614` | Clean (`0` tracked) | 282 stdlib `.agni` files (190,458 LOC) |
| First-party packages | `C:\repos\clynx-packages` | `master` | `1ddbcbfe9b8a35734648805dc3492ed06f7ef9c6` | Clean (`0`) | 25 packages, 517 `.agni` files (482,108 LOC) |
| Vortex Agni port | `C:\repos\vortex-crux` | `dev` | `902e52f9424b0d59de75c4823760e78db64365d8` | Clean (`0`) | 833 `.cx` files (771,385 LOC); pinned to older `vortex-cc` (`crux.exe`) — **not** used to infer current Agni behavior |

- **Available binaries:** `C:\repos\cairn\build-release\agni.exe` and `agnic.exe` (`0.4.1-prototype`, LLVM `23.1.1`, host/target `windows-x64`, `x86_64-pc-windows-msvc`).
- **Build identity caveat:** `build-release\agnic.exe` was built `2026-12-15 15:00:10 -0500` (10 commits prior to `HEAD` `79ca0f8c7` at `16:37:28 -0500`; timestamp alone does not identify exact commit SHA). All measurements below are labeled **Historical (`15:00:10` binary)** and must **not** be combined into A/B comparisons with a fresh `HEAD` rebuild (`AS-01`).

### 3.2 Authoritative 25-Package Baselines (Original vs Isolated Prepared Copy)

Commands:
- **Original state:** `agni check --manifest-path <pkg>/agni.toml --cache-dir <scratch>/orig_cache --lint --no-daemon`
- **Prepared scratch copy:** `robocopy packages <scratch>/packages /E /XD .agni .crux build target .git` → per package `agni fetch --manifest-path <m> --offline` → `agni check --manifest-path <m> --cache-dir <scratch>/cache --lint --no-daemon`

| Package | Lockfile (Orig) | Orig Exit | Orig State / Diagnostic | Orig Warns | Prepared Exit | Prep Warns | `W0928` Needless | `W0928` Discarded Err | `W0930` | `W0933` |
|---|---|---|---|---:|---|---:|---:|---:|---:|---:|
| `cord` | Present | 1 | `PKG0007` stale lockfile (direct) | 0 | 0 | 59 | 6 | 18 | 0 | 0 |
| `http-conditional` | Absent | 0 | Pass | 2 | 0 | 2 | 0 | 0 | 0 | 0 |
| `http3` | Present | 1 | `PKG0007` stale lockfile (direct) | 0 | 0 | 66 | 61 | 4 | 0 | 1 |
| `jobs` | Absent | 0 | Pass | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| `knot` | Present | 1 | `PKG0007` stale lockfile (direct) | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| `loom` | Present | 1 | `PKG0007` stale lockfile (direct) | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| `quic` | Absent | 0 | Pass | 57 | 0 | 57 | 45 | 0 | 0 | 4 |
| `redis` | Absent | 0 | Pass | 105 | 0 | 105 | 42 | 18 | 0 | 2 |
| `rhift` | Present | 1 | `PKG0007` stale lockfile (direct) | 0 | 0 | 3,964 | 723 | 224 | 0 | 40 |
| `s3` | Absent | 0 | Pass | 27 | 0 | 27 | 17 | 3 | 2 | 0 |
| `seam` | Absent | 1 | `PKG0007` deps not prepared (absent lockfile) | 0 | 0 | 354 | 132 | 72 | 9 | 1 |
| `skein` | Absent | 0 | Pass | 80 | 0 | 80 | 15 | 34 | 0 | 0 |
| `smtp` | Absent | 0 | Pass | 23 | 0 | 23 | 2 | 3 | 0 | 6 |
| `spool` | Absent | 1 | `PKG0007` deps not prepared (absent lockfile) | 0 | 0 | 44 | 18 | 3 | 0 | 1 |
| `sql-odbc` | Absent | 0 | Pass | 37 | 0 | 37 | 22 | 0 | 0 | 6 |
| `sql-sqlite` | Absent | 0 | Pass | 51 | 0 | 51 | 28 | 0 | 0 | 13 |
| `sql-table` | Absent | 0 | Pass | 1 | 0 | 1 | 0 | 1 | 0 | 0 |
| `sql-wire` | Absent | 0 | Pass | 553 | 0 | 553 | 112 | 63 | 0 | 59 |
| `syn` | Present | 0 | Pass | 50 | 0 | 50 | 7 | 10 | 4 | 0 |
| `tally` | Absent | 0 | Pass | 21 | 0 | 21 | 9 | 0 | 4 | 0 |
| `validate` | Present | 0 | Pass | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| `veyl` | Present | 1 | `PKG0007` stale lockfile (direct) | 0 | 0 | 2,898 | 401 | 527 | 0 | 33 |
| `warp` | Present | 1 | `PKG0007` stale lockfile (direct) | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| `weft` | Present | 1 | `PKG0007` stale lockfile (direct) | 0 | 0 | 1,451 | 282 | 212 | 174 | 216 |
| `yaml` | Present | 0 | Pass | 63 | 0 | 63 | 19 | 4 | 0 | 10 |
| **Total (per-invocation sum)** | — | **15 pass / 10 fail** | 8 stale + 2 unprepared | **1,070** (1,070 unique) | **25/25 pass** | **9,906** (**9,832** unique) | **1,941** | **1,196** | **193** | **392** |

**Identity & classification rules (reconciling 9,906 vs 9,832 and `W0928` 1,941/1,196):**
- **Original vs Prepared:** Keep the unmodified 25-package state (**15 pass / 8 stale lockfile / 2 absent lockfile**, 1,070 warnings) strictly separate from the isolated prepared-copy baseline (**25/25 pass**, 9,906 per-invocation / 9,832 unique warnings).
- **Diagnostic identity:** Unique diagnostics are keyed by `(code, canonical_file, start_byte, end_byte, message)`. The 74-warning delta (`9,906 - 9,832`) is cross-invocation duplication when a consumer package emits warnings in a shared dependency path; per-owner counts assign each unique diagnostic to the package directory owning `canonical_file`.
- **`W0928` split:** Per-invocation column sums in the table above are exactly **1,941** needless `discard` (message prefix ``needless `discard` ``, `fixes[0].applicability == "machine_applicable"`) and **1,196** discarded error payloads (`fixes == []`), summing to **3,137** (correcting the earlier `1,934 / 1,203` footer discrepancy).
- **Fixability from JSON `fixes[]` (never inferred by code alone):** Direct JSON inspection (`agni check --lint --no-daemon --json`, verified across 18 non-`AS-06`-conflicted packages on rebuilt `HEAD` `92656fe43`: 4,973 warnings = 4,323 `src` + 650 `tests`, 0 `examples`/`generated`/`transitive`) confirms:
  - **Diagnostics with `machine_applicable` `fixes[]`:** `W0928` needless-discard (now `W0938`), `W0920`, `W0921`, `W0922`, `W0923`, `W0930`, `W0933`, `W0934`, `W0935` — **100%** of sampled edits were non-overlapping (1,589/1,589 non-overlapping; 1,211 `src` + 378 `tests`). Across the full 25-package prepared baseline (~3,865 warnings in these codes), **193 `W0930` items carry a JSON fix but MUST be treated as human-judgment** pending cross-target (`windows-x64`, `linux-x64`, `macos-arm64`) verification, leaving **~3,672** mechanical auto-fix candidates (split across `src/` and `tests/`, requiring `agni fix --test` for test files — e.g. `s3` has 22 machine-applicable fixes: 8 in `src/` and 14 in `tests/s3_loopback.agni`).
  - **Human-judgment items (`fixes == []`):** `W0932` missing `SAFETY` (2,961), `W0925` lossy cast (1,772), `W0928` discarded error payload (1,196), `W0927` dead private item (29), `W0926` unreachable (9) → **5,967** non-auto-fixable warnings (+ 193 `W0930` cross-target review = **6,160** review-required).

### 3.3 Historical Compiler Build Baseline (`15:00:10` binary, isolated `bench_app` consuming `redis::resp`)

Single-run exploratory profile (`--no-daemon --timings`, `windows-x64`; **not** a multi-rep A/B baseline):

| Scenario | Wall (ms) | Total (ms) | `resolve_and_typecheck` (ms) | `object_generation` (ms)* | `link` (ms) | Bodies | Borrows | Inst Req / New | Part Keys | Peak RSS (MiB) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `dev_clean` (`O0`) | 1,998 | 1,937.2 | 175.2 | 1,033.1 | 571.2 | 167 | 3,065 | 1,155 / 272 | 46 | 287.6 |
| `dev_warm` (`O0`) | 106 | 79.4 | — | — | — | 0 | 0 | 0 / 0 | 0 | — |
| `dev_priv_edit` (`O0`) | 1,662 | 1,613.9 | 155.1 | 4.7 | 970.0 | 101 | 1,708 | 272 / 272 | 46 | 159.7 |
| `dev_pub_edit` (`O0`) | 1,679 | 1,637.6 | — | — | — | 101 | 1,708 | 972 / 272 | 46 | — |
| `dev_new_inst` (`O0`) | 1,197 | 1,156.6 | — | — | — | 101 | 1,709 | 974 / 273 | 46 | — |
| `rel_clean` (`O2`) | 2,330 | 2,259.6 | 157.5 | 3,150.5* | 766.5 | 167 | 3,066 | 1,157 / 273 | 47 | 373.7 |
| `rel_warm` (`O2`) | 89 | 64.0 | — | — | — | 0 | 0 | 0 / 0 | 0 | — |

*\*`object_generation` sums overlapping worker CPU time across 10 threads; `wall` is end-to-end process wall time. `timings.measure("link", ...)` (`src/main.cpp:4887-4900`) measures only the native linker subprocess (`lld-link`), excluding `exe_record` and `publish`. On `dev_priv_edit`, 45/46 CGUs were reused (`llvm_cgus = 1`), `instance_verdict_hits = 272/272`, and `link = 970 ms` dominated wall time (tracked in `AS-17`).*

- `redis` standalone `agni check --no-daemon` (3 reps): clean `538, 546, 451 ms` (median **538 ms**); warm `457, 470, 455 ms` (median **457 ms**).

### 3.4 Evidence Gaps
- **Matching `HEAD` rebuild & 5-rep quiet-host baselines** (`daemon` vs `--no-daemon`, `dev` vs `release`, Linux x64, ARM64 cross-ABI) remain to be run under `AS-01`.
- **Resolved implicit `Deref` hop counts** cannot be measured lexically; requires compiler counter instrumentation (`AS-19`).
- **Runtime microbenchmarks** (throughput, latency, allocations, code size) are defined as matched A/B gates in the roadmap rather than estimated.

---

## 4. Reconciled Construct Inventory (1.44M LOC)

**Methodology:** Comment- and string-stripped (`//`, nested `/* */`, `"..."`, `"""..."""`, `$"..."`, `'c'`) lexical scan (`RegexOptions.NonBacktracking`) across 6 strictly disjoint buckets. Every row's matching-file count is guaranteed `<=` bucket file count:
- `stdlib`: `C:\repos\cairn\stdlib\**\*.agni` (**282 files / 190,458 LOC**)
- `pkg_src`: `packages\*\src\**` excl `vendor/`, plus `rhift/capi/src`, `rhift/shaders/src/lib.agni` (**311 files / 309,467 LOC**)
- `pkg_test`: `packages\**\tests\**` (**147 files / 61,169 LOC**)
- `pkg_ex`: `examples/`, `samples/*/src/`, `veyl/tools/` (**36 files / 12,077 LOC**)
- `pkg_gen`: `rhift/bindings/` (5), `veyl/bindings/` (1), `quic/src/vendor/ngtcp2.agni` (1), `sql-sqlite/src/vendor/sqlite.agni` (1), `rhift/shaders/src/gen_*.agni` (15) (**23 files / 99,395 LOC**)
- `vortex` *(older `.cx` pin — reported separately, not used to infer current Agni)*: `C:\repos\vortex-crux\**\*.cx` excl `out/`, `reference/`, `.claude/`, `.crux/`, `.wt/`, `Saved/`, `logs/` (**833 files / 771,385 LOC**)

Counts formatted as `hits/files` (lexical candidates unless marked `[compiler]`):

| Construct | `stdlib` (282) | `pkg_src` (311) | `pkg_test` (147) | `pkg_ex` (36) | `pkg_gen` (23) | `vortex` (833, old pin) |
|---|---:|---:|---:|---:|---:|---:|
| `gen fn` / `yield` | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| Written receiver view `.{` | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| `reflect struct` / `reflect c struct` | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| `@layout::cb_element` | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| `defer await` | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| `match` arm guard | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| `linear enum` | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| `@meta::fields` | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| `defer` (sync) | 0/0 | 2/1 | 0/0 | 0/0 | 0/0 | 0/0 |
| `consume self` | 2/1 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| `params` decls (call sites: 0 in pkgs, 31 in cairn `.agni` tests) | 55/3 *(25 `conn`, 24 `async_sql`, 6 `pool`; 56th was doc comment `conn.agni:259`)* | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| `new <Type>` / `try new` / `new fn` | 14 / 0 / 13 | 15 / 2 / 95 | 11 / 0 / 4 | 2 / 2 / 0 | 0 / 0 / 0 | 1 / 1 / 0 |
| `distinct` | 10/2 | 20/11 | 0/0 | 0/0 | 96/2 | 0/0 |
| `wraps` | 3/2 | 9/6 | 0/0 | 2/2 | 0/0 | 2/2 |
| `@task::local` / `@task::no_share` | 27/3 · 26/2 | 0/0 · 15/3 | 5/2 · 1/1 | 0/0 | 0/0 | 0/0 |
| `@task::not_across_await` / `@task::fixed` | 4/3 · 1/1 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| Expr-body `fn ... =>` | 0/0 | 184/49 | 0/0 | 0/0 | 0/0 | 1,496/317 |
| `c struct` | 123/25 | 124/16 | 14/5 | 13/3 | 3,318/16 | 27/8 |
| `c enum` | 25/6 | 24/1 | 0/0 | 0/0 | 939/5 | 0/0 |
| `c union` | 9/3 | 1/1 | 0/0 | 0/0 | 58/4 | 0/0 |
| `c opaque` | 44/5 | 0/0 | 0/0 | 0/0 | 20/5 | 0/0 |
| `fails` | 2,747/176 | 3,452/197 | 237/71 | 128/21 | 1,853/2 | 1,069/148 |
| `Result<` | 275/16 | 302/29 | 48/19 | 0/0 | 0/0 | 20/7 |
| `discard` (all / `try` / `move`) | 946 / 88 / 120 | 2,550 / 87 / 96 | 1,746 / 189 / 193 | 369 / 13 / 33 | 34 / 0 / 0 | 11,472 / 69 / 415 |
| Eligible return-move candidates (`return move` / `ok` / `err`) | 849 (369/346/134) | 1,917 (1120/382/415) | 134 (127/7/0) | 33 (13/20/0) | 0 | 1,945 (1759/164/22) |
| Non-return `ok(move ...)` (excluded from above) | 32 | 38 | 1 | 4 | 0 | 3 |
| `Fn(` / `FnMut(` / `FnOnce(` | 87 / 73 / 62 | 232 / 0 / 24 | 2 / 0 / 0 | 0 / 0 / 0 | 0 / 0 / 0 | 0 / 5 / 0 |
| `ref struct` / `ref enum` / `<ref ` | 202/68 · 3/3 · 483/84 | 93/34 · 3/3 · 440/61 | 7/4 · 0/0 · 3/1 | 1/1 · 0/0 · 0/0 | 0/0 | 26/22 · 0/0 · 105/22 |
| `from` fn-header / `from self` (incl. field `from self;`) / `W0933` `[compiler]` | 123/33 · 42/13 · — | 335/55 · 347/54 · 392 | 4/3 · 0/0 · — | 0/0 | 0/0 | 211/75 · 158/48 · — |
| `linear struct` / `<linear ` | 2/1 · 65/13 | 33/8 · 12/3 | 0/0 | 0/0 | 0/0 | 0/0 · 4/1 |
| `interface` | 81/30 | 39/30 | 1/1 | 0/0 | 0/0 | 6/6 |
| `impl unsafe Transfer` / `Share` / `W0930` `[compiler]` | 62/40 · 46/37 · — | 155/42 · 133/34 · 193 | 8/5 · 8/5 · — | 0/0 | 0/0 | 0/0 |
| `if let` / `while let` / `let Type {` | 2,149 · 24 · 16 | 5,458 · 70 · 93 | 1,095 · 1 · 0 | 104 · 4 · 0 | 2 · 0 · 0 | 11,238 · 13 · 116 |
| `@meta::annotation` / `const for` | 18/6 · 66/9 | 88/13 · 107/13 | 6/3 · 2/2 | 0/0 | 0/0 | 8/1 · 5/1 |
| `impl Deref` / `DerefMut` (resolved hops: Unverified) | 7/5 · 3/3 | 0/0 | 0/0 | 0/0 | 0/0 | 0/0 |
| Struct init `..` | 0/0 | 159/21 | 449/31 | 34/10 | 0/0 | 398/45 |
| `ref T: Text` | 227/47 | 456/47 | 0/0 | 0/0 | 0/0 | 0/0 |

*Pseudocode for return-move scan: strip `//` and `/* */` comments; match `\breturn\s+move\s+[A-Za-z_]\w*(?:\.[A-Za-z_]\w*)*\s*;`, `\breturn\s+ok\s*\(\s*move\s+...\s*\)\s*;`, and `\breturn\s+err\s*\(\s*move\s+...\s*\)\s*;`. These are lexical candidates; final legality requires `return_move_place` (`src/checker.cpp:22642-22651`) to exclude projections through `&`, `&mut`, or `own`.*

---

## 5. Evaluation of All 21 Prior Proposals (Revised Verdicts)

Every proposal is evaluated against 4 alternatives (Keep / Existing rules / Library / Language change) and Spec F1–F8 (`Crux_Language_Spec.md:49-68`). Uncompiled/proposed syntax is labeled `[PROPOSED]`.

1. **Retire experimental `gen fn` and `yield` (`AS-03a`) — Remove (High confidence; reopens `LD-030`).**
   - `gen fn` shares coroutine framing with `async` (`async_transform.cpp:1165-1277`, `lowering/async.cpp:223-248`), which **must remain** for `async fn`, but forces permanent retention of the `E0209` `frame_loans()` branch (`:1267`) because `Iterator.next` takes `&mut self` (not `pin self`). 0/0 usage across 1.44M LOC.
   - Working `Iterator` replacement (note required `type Item` per `stdlib/std/iter.agni:12-15`):
     ```agni
     struct RangeStep impl Iterator { cur: usize; end: usize; }
     type RangeStep.Item = usize;
     fn RangeStep.next(self: &mut Self): usize? {
         if (self.cur >= self.end) { return null; }
         let v = self.cur; self.cur += 2; return v;
     }
     ```
2. **Remove written receiver views `.{...}` (`AS-15`) — Keep `L-OWN.8` package inference; Defer removing written `.{...}`.**
   - Two-package probe (`appb` → `liba`) verified `E0202` across package boundaries with diagnostic suggesting `.{a}`. Zero current usage does not by itself prove no multi-package ECS/world API will need disjoint cross-package borrows; re-evaluate after Vortex migration plus concrete two-package disjoint-borrow assessment.
3. **Replace `new T` with library constructor — Keep (`UQ-03` resolved by decision).**
   - `Expr::New` (`parser.cpp:3783-3807`) covers `new T` (43), `try new T` (5), and `new fn`/`new async fn` closure boxing (112). Library `Box.new(...)` blurs `LD-040` allocation visibility vs `T.new()` and cannot replace `new fn [...]` without new boxing mechanics. Retained explicitly.
4. **Replace `discard` with `_ = expr;` — Keep `discard` (`UQ-02` resolved by decision); Split overloaded `W0928` (`AS-04`) and run safe `W0938` cleanup (`AS-05`).**
   - `W0928` previously conflated 1,941 machine-fixable needless `discard`s with 1,196 review-required discarded error payloads (`src/lint.cpp:1174-1264`). `AS-04` splits needless `discard` to `W0938`; `discard` itself is kept to preserve intentional error suppression, early destruction (`discard move x`), loan termination (`discard r`), and linear obligations.
5. **Replace `distinct` with single-field structs — Keep (Protect).**
   - `layout.cpp:221-228` and `lowering/c_abi.cpp:141-144` unwrap `distinct` transparently to scalar `repr` across Win64/SysV/AAPCS64; `bind_c.cpp:891, 1297-1313` emits 96 non-nullable Vulkan handles as `distinct`. A 1-field `c struct` is an aggregate, not ABI-equivalent.
6. **Remove/respell `reflect struct` (`AS-03d`) — Investigate / Prototype (NOT "zero migration cost").**
   - `bind_c.cpp:76, 588-597, 3626` emits `pub reflect c struct <NAME>` for `std::dylib` `load_table<T>`/`resolve_table<T>` (`E0872`, `checker.cpp:4582`, `stdlib/std/dylib.agni:362-430`). Although 0 handwritten declarations exist in `clynx-packages`, removing the modifier requires updating `bind-c` generation, `dylib` tests, and descriptor compatibility. Compare keeping `reflect c struct` vs `@meta::reflect` annotation vs explicit library descriptors; keep `@meta::fields("all")` private-field visibility completely independent.
7. **Consolidate `@task::*` & `@layout::cb_element` — Split:**
   - `AS-03b`: **Remove** unsupported `@layout::cb_element` (`src/annotations.cpp:110`, effective mask `0`, always `E0901`, absent from `features.toml`/`feature_inventory.inc`); preserve helpful diagnostic if written.
   - **Keep** `@task::local` (32) and `@task::no_share` (42) on `async fn` (anonymous op types have no `struct` decl).
   - `AS-13`: **Defer / Prototype** folding `@task::not_across_await` (4) and `@task::fixed` (1) into sealed capability contracts only if it simplifies capability derivation without F4 regression.
8. **Preserve `params` variadic keyword (`AS-11`) — Keep & Protect (Retained by decision; retirement reversed).**
   - **55** declarations in `stdlib` (25 `std/sql/conn.agni`, 24 `std/sql/async_sql.agni`, 6 `std/sql/pool.agni`; the 56th match was a doc comment at `conn.agni:259`), 31 `.agni` test call sites in `cairn`. Retained as a permanent, stack-packed, zero-allocation variadic slice mechanism for ergonomic heterogeneous borrowed slices (`params args: Slice<&SqlEncode>`); `AS-11` is reclassified to preservation, manual documentation (`docs/manual/11-arrays-views.md`), and compiler/LSP/formatter regression coverage.
9. **Replace `wraps` with explicit error conversion — Keep (Protect).**
   - 16 declarations prevent hundreds of lossy manual mapping arms while enforcing strict 1-hop nominal wrapping (`E0305`, `checker.cpp:22522-22605`) with zero allocation.
10. **Remove expression-bodied named functions (`fn f(): T => expr;`) — Keep (Protect).**
    - 184 in `pkg_src` (182 in `veyl`), 1,496 in `vortex`; ~35 LOC parser desugaring (`parser.cpp:6169-6206`), zero checker/lowering cost.
11. **Consolidate C declarations (`c struct`, `c enum`, `c union`, `c opaque`) — Keep (Protect).**
    - Distinct C ABI & type rules: `c enum` is open (requires `_`, allows aliases), preserving closed native `enum` exhaustiveness; `c opaque` is pointer-only; `c struct`/`c union` carry C layout/bitfields/GPU rules.
12. **Evaluate `defer` and `defer await` separately (`AS-14`, `AS-18`) — Split:**
    - **Sync `defer`:** **Keep & Adopt** (`AS-18`). Runs lazily on normal block exit, early `return`, `break`, `continue`, failing `try` — **never on panic/abort** (`Spec:581, 610`, `runtime/panic.c:280-292`). Proven useful in `warp/src/migrate.agni` (2 advisory-lock blocks) and directly applicable to many of `sql-wire`'s 94 `self.end_call()` sites (with explicit scoping for retry loops, nested `close_cursor()`, and returned `&mut self` borrows).
    - **`defer await` (`AS-14`):** **Evaluate / Prototype removal** — 0/0 uses; runs shielded under executor grace on normal exit, `return`, and cancellation, falling back to sync cleanup on abrupt frame drop or grace expiry (`Spec:618`). Evaluate against real cancellation requirements before deciding removal.
13. **Consolidate `fails E` and `Result<T, E>` — Keep both (already unified `Type::Result`).**
    - 9,486 `fails` signatures vs 645 `Result<T, E>` stored/generic types; clarify canonical usage in docs.
14. **Review implicit moves independently — Keep `L-DX.2` boundary; Reject implicit call/assignment/field moves; `AS-16` Prototype `Foo { move a }` only if demand warrants.**
    - `move_return_value` (`checker.cpp:22642-22684`) covers `return` / `ok` / `err` / match-in-return / interface cast in return for locals and value-struct fields (never through `&`/`&mut`/`own`). Owning closure captures infer moves (`L7.8`). Ordinary calls/assignments/field init stay explicit (`LD-020`, Principle 1).
15. **Simplify `Fn`, `FnMut`, `FnOnce` — Keep (Protect).**
    - Maps 1-to-1 to `&self`, `&mut self`, `self`; `weft` needs shared concurrent `Fn + Share + Transfer` (232 sites); `W0934`/`W0935` already police over-strict bounds.
16. **Infer `ref` on private aggregates (`AS-12`) — Experimental Prototype; Keep public `ref` and explicit `<ref T>` (`UQ-01` resolved by decision).**
17. **Narrow `linear` types — Keep (Protect).**
    - Required by `rhift` GPU handles (72), `veyl` `BatchTxn`, `jobs` `Handle<linear R>`, and `BufWriter` (`LD-035`). Cancellation rollback enforced via `E0208` (`L10.0b`).
18. **Simplify interfaces, associated types, `own I` — Keep (Protect).**
    - `associated_projection.hpp` is bounded; removing associated types breaks `Iterator`, `Operation`, `Deref`, and `rhift::hal::Backend` ergonomics/zero-overhead static dispatch.
19. **Simplify borrowing across `await` — Keep `L10.4`/`L10.5`/`L10.9` (Protect).**
    - Flow-based `pin` + lifted `E0209` + `@task::not_across_await` (`E0923`) already removed `AtomicShared` + `.lock()` workarounds.
20. **Evaluate match guards, destructuring, `if let`, `while let` — Split:**
    - **Keep** `if let` (19,946), `while let` (112), whole-value struct destructuring `let Type { ... } = move x;` (225).
    - **`AS-03c` (`match` arm guards):** **Prototype removal before deciding** — 0/0 uses, **but** guards implement ordered fallthrough to `retries[arm_index + 1]` (`lowering/expressions.cpp:2468-2538, 3038-3060`) with single scrutinee evaluation, shared or-pattern bindings, `E0313` no-move safety, and non-exhaustiveness. Retain guards if equivalent replacements for ordered overlapping arms are substantially worse.
21. **Bound compile-time reflection (`@meta`) and `const for` — Keep & Freeze Boundary (Protect).**
    - Used across 9+ packages + Vortex wire codecs; `const_eval.cpp` enforces `step_budget` and incremental summary tracking. Freeze to read-only, typed, visibility-respecting, deterministic reflection.

---

## 6. Deep-Dive Audits & Independent Findings

### 6.1 `AS-09`: `consume self` vs Safe Destructuring vs `forget`/`Uninit`
- `tests/test_l7_8_l7_11_ldx4.py:147-306` proves `consume self` skips the outer `drop fn` while remaining owned fields still drop **exactly once**, rejects unconsumed linear fields (`E0208`), rejects live loans (`E0202`), rejects `async fn` (`E0901`), and is defining-module-only.
- `std::memory::forget` (`stdlib/std/memory/core.agni:71-73`) skips **all** drops (leaks nested owned fields) and rejects `linear T` (`E0102`); `Uninit` never drops anything. **Blanket `forget`/`Uninit` replacement is semantically invalid and rejected.**
- Whole-value destructuring `let Self { .. } = move self;` (`Spec:609`) skips outer `drop fn`, drops hidden `..` fields in reverse order, rejects hiding linear fields (`E0208`), is defining-module-only, and needs **no new `unsafe`**. `AS-09` is therefore reopened as a focused equivalence investigation (including partial moves before `consume self`, multi-field drop order, linear fields, live loans, success/failure paths); **keep `consume self`** if any safe pattern lacks an equivalent destructuring form.

### 6.2 `AS-18`: Recurring Resource-Management Patterns (`sql-wire`)
- Verified **94** `self.end_call()` sites across 16 functions in `packages/sql-wire/src/pg/conn.agni` (26 in `execute_batch_pipeline` alone!), plus **21** `end_wire_call()` in `mysql/conn.agni` (15 in one batch fn) and **8** in `tds/conn.agni`.
- Narrowly scoped `defer self.end_call()` cleanly replaces ~56 sites across 11 single-call functions (`exec_simple_internal`, `prepare`, `close_cursor`, `execute_batch_pipeline`, `copy_in_send_chunk/finish/abort`, `copy_out_next_chunk/drain`, `describe_columns`, `wait_notification`), **but** naive function-scoped `defer` runs too late in three verified patterns:
  1. **Retry loops** (`PgConn.execute:3302-3358`, `open_cursor:3397-3540`): must scope `defer` inside the retry loop body so `end_call()` runs before `continue`.
  2. **Nested `close_cursor()` re-entry** (`open_cursor:3530/3585`, `fetch:3681/3700`): must end in an inner block before `bind_row()`, whose error branch calls `close_cursor()` (which itself calls `begin_call()`/`end_call()`).
  3. **Returned `&mut self` borrows** (`copy_in:5092-5170`, `copy_out:5386-5465`): must end in an inner block before constructing `PgCopyIn`/`PgCopyOut` (`from self`).

### 6.3 `AS-06`: 19 Free-Fn/Method Pairs & `std::sql` Vocabulary
- **19 pairs audited:** **18 Equivalent** (`ArrayList.{try_extend_from_slice, extend_from_slice}` + 16 `std::slice` pairs: `swap`, `split_first_mut`, `split_last_mut`, `split_at_mut`, `get_two_mut`, `checked_get_two_mut`, `copy_from`, `fill`, `eq`, `starts_with`, `ends_with`, `find` [excluded], `eq_ignore_ascii_case`, `contains_ignore_ascii_case`, `sort_unstable_by`, `select_nth_unstable_by`, `try_sort_by_in`); **1 Adaptable** (`std::slice::find(view, value: T)` by value vs `Slice.find(self, value: &T)` by borrow — migration: `slice::find(v, x)` → `v.find(&x)`).
- **`std::sql` vocabulary (Agni forbids method overloading, `Spec:166`):**
  - Sync `_sv` = monomorphic `StringView` + `params: Slice<SqlParam>` (for `SqlExecutor` object safety); async `_sv` = parameterless (`AsyncStatement.exec_sv(self)` takes 0 args!) with **no** distinct wire protocol (`async_sql.agni:556-560` creates `let empty: SqlParam[0] = [];` and calls the exact same `start_execute`).
  - **Proposed unified non-overloaded vocabulary:** `exec(sql: StringView, params: Slice<SqlParam>)`, `query_rows(sql: StringView, params: Slice<SqlParam>)`, `query<T>(...)`, `query_one<T>(...)`, `scalar<T>(...)`, `prepare(sql: StringView)`, `exec_stmt(stmt: &SqlStatement)`, `exec_args(sql: StringView, ...)` across `SqlExecutor`, `Connection`, `Tx`, `Savepoint`, `PooledConn`, `AsyncConnection`, `AsyncTx`, `AsyncPooledConn` (and `Statement`/`AsyncStatement` taking `params: Slice<SqlParam>`). Keep old `exec_sv`/`query_rows_sv` as `@lint::deprecated` shims during migration *(subsequently executed in Phase 2 as a coordinated cutover with 0 shims; see §7.1)*.

### 6.4 `AS-07` & `AS-08`: Empty Slices & `ref T: Text` vs `StringView`
- **`ArrayList.new()` (`array_list.agni:72-89`) does NOT allocate** (0-cap `dangling<T>()`). Because `Slice.empty()` is rejected by `checker.cpp:35701` (sealed `Slice` methods require `self: Self`), `std::slice::empty<T>(): Slice<T>` is the single canonical zero-allocation, aligned, static-lifetime empty-slice helper (`AS-07`).
- **Existing contextual view coercions (`src/checker.cpp:18969-19005`):** The compiler already coerces `&String` / `&mut String` → `StringView` (via `.view()`), `&ArrayList<T>` / `&mut ArrayList<T>` → `Slice<T>` (via `.as_slice()`), and `&mut ArrayList<T>` → `SliceMut<T>` (via `.as_mut_slice()`) whenever the target type is known. Callers passing `&my_string` to a `StringView` parameter therefore need **no** `.view()` boilerplate.
- **`S3Config.custom` (`packages/s3/src/config.agni:188`) & `redis` scope:** $k^4$ on `S3Config.custom` is a theoretical bound; all **8/8** concrete calls in `packages/s3/` pass `StringView`/literals (`0` pass `String`/`&String`). In `packages/redis/src/`, there are **60** generic `<ref T: Text>` functions package-wide: **44** in `client.agni` (**39** directly on `RedisClient`), 8 in `pool.agni`, 5 in `config.agni`, and 1 each in `diag.agni`, `error.agni`, `resp.agni`. Converting read-only text wrappers to `StringView` simplifies signatures immediately; measure actual instantiation/IR effects via matched-revision `--timings` rather than assuming speedups or forcing `@codegen::inline`.

### 6.5 `AS-10`, `AS-17`, `AS-19`: Snapshot Reuse, Link Latency, & Implicit Behavior
- **`AS-10` (`std_snapshot`):** `src/main.cpp:2055-2090, 2441-2510, 2857-2872` + `src/std_snapshot.cpp:5734-6175`. `std_snapshot_hit = 1` is set only when `std_hydrated_units > 0`; it can be `0` when root imports 0 stdlib units directly (hydrated via `pkg_snapshot`), when `decl_only_std` prevented publish, or on silent all-or-nothing fallback. Trace actual cause on a matching `HEAD` build before claiming savings.
- **`AS-17` (Incremental link latency):** `dev_priv_edit` spent **970 ms** in `link` (`lld-link`, launched suspended with CPU affinity cap on Windows PDB links per `windows-debug-link.md`) vs **4.7 ms** in `object_generation` (45/46 CGUs reused). Coordinate with `L4.8` to separate linker startup, input volume, PDB/debug work, and driver overhead.
- **`AS-19` (Implicit behavior):** Verified **8-step** user `Deref`/`DerefMut` cap (`src/checker.cpp:23740`, 7 sites, separate from unbounded built-in `&`/`&mut`/`own` deref; raw pointers consume a slot), contextual view coercions (`&String` / `&mut String` → `StringView`, `&ArrayList<T>` / `&mut ArrayList<T>` → `Slice<T>`, `&mut ArrayList<T>` → `SliceMut<T>`, `checker.cpp:18969-19005`), `ops::*` calls, lazy `IndexMut`/`DerefMut` promotion, fat-pointer interface coercions, 1-hop `wraps`, `move_return_value`, closure capture inference, and `..` default field evaluation (`checker.cpp:26055-26069`). Resolved `Deref` hop counts remain **Unverified** pending compiler telemetry.

### 6.6 Spec / Manual / Compiler Contradictions
8 verified drifts (all targeted and resolved by `AS-02`): (1) `Crux_Language_Spec.md:421, 424` receiver-view scope ("defining module" vs `:1936`/`borrowing.cpp:2329` "same package"); (2) `:1051` removed `inline fn` → `@codegen::inline`; (3) `Crux`/`Agni`/`cruxc` naming mix; (4) `:426, :482` stale future-tense; (5) `docs/manual/13-diagnostics.md:573` `E0212` synced with `src/diagnostic_index.inc` & `06-borrowing.md:1211`; (6) `language-review-summary.md` annotated for deferred `L-OWN.6`; (7) dead `@layout::cb_element` removed in `AS-03b`; (8) Intro Manual vs Advanced Reference tiering in `docs/manual/README.md` + `params` docs in `11-arrays-views.md`.

---

## 7. Phase 4 Execution Outcomes & Verified Metrics (2026-12-15)

### 7.1 Toolchain, Stdlib & Package Outcomes
- **`AS-01` (Rebuilt HEAD & 25/25 packages):** Rebuilt `C:\repos\cairn\build-release\{agni,agnic}.exe` (`0.4.1-prototype`, LLVM `23.1.1`, Ninja Release) at `HEAD` `92656fe43` (parent `79ca0f8c7`). Refreshed 8 stale lockfiles (`declaration` hashes only) + generated 2 new lockfiles (`seam`, `spool`). Final verification: **282/282** stdlib `.agni` files check cleanly (0 errors), **25/25** `clynx-packages` pass `agni check` (exit 0) and **25/25** pass `agni test` (exit 0; e.g. `rhift` 21+6, `veyl` 153, `weft` 44+5, `sql-wire` 2+1, `s3` 3).
- **`AS-04` (Lint split, `W0939`, `agni fix --code`/`--test`):** `W0928` restricted to discarded error payloads (`fixes: []`); `W0938` added for needless `discard` (machine-applicable fix, accepting transitional `allow(w0928)`/`allow(w0938)`); `W0939` added for typed redundant return `move`; `agni fix --code` and `agni fix --test` added. Verified by `test_as04_lint_and_fix.py` (2/2), `migrate-fixit`, and `l8-2-discard-lint`.
- **`AS-05` (Ecosystem lint & `W0930` sweep):** Applied 499 mechanical fixes across 45 touched stdlib files (`W0939`: 309, `W0938`: 159, `W0921`: 20, `W0922`: 8, `W0933`: 3) and ~3.9k mechanical fixes across all 25 packages (`W0938,W0939,W0933,W0921,W0922,W0934,W0935`, `src` + `--test`). Removed **184/193** `W0930` redundant `impl unsafe` assertions (`weft` 174, `syn` 4, `tally` 4, `s3` 2) only after verifying identical sets and 0 remaining `W0930` on `windows-x64`, `linux-x64`, and `macos-arm64`; **retained `seam`'s 9 `W0930`** because `seam` (via `veyl`/`rhift` deps) has pre-existing Linux/macOS compile errors (`E0110` `platform/monotonic_ms`, `rhift` `null_backend/swapchain.agni:481` `E0102`), making cross-target equivalence unverifiable. Left `W0928` discarded errors, `W0925`, `W0927`, `W0920`, and `W0932` untouched.
- **`AS-06` & `AS-07` (Stdlib unification & `std::slice::empty<ref T>()`):** Removed all **19** duplicate free functions (`std::slice` 17 + `ArrayList` 2, 0 shims; updated 225 stdlib sites, 45 package sites, and 148+ repo test sites across 13 test files). Unified `std::sql` sync & async vocabulary across all 9 types (`SqlExecutor`, `Connection`, `Tx`, `Savepoint`, `PooledConn`, `Statement`, `Async*`), removing all `*_sv` methods and preserving all `params`-based `*_args` methods; cleaned 29 dead private helpers in `stdlib/std/sql/async_sql.agni`. Added `@runtime::lang_item("slice_empty")` on `pub fn empty<ref T>(): Slice<T>` in `stdlib/std/slice.agni` (not `Slice.empty()`, because sealed `Slice` methods require `self: Self` per `checker.cpp:35701`), with `StaticEmptySlice` origin tracking requiring `SharedReference && slice()` (`checker.cpp:9673,35420,35994`) so borrowed element types (`Tag`, `StringView`, `Arg`) work safely without mutability leaks; replaced 86 `[0]`-array workarounds across packages.
- **`AS-08` (`StringView` standardization):** Converted 36 read-only `<ref T: Text>` functions in `stdlib` (`unicode.agni` 13, `base32.agni` 8, `escape.agni` 13, `saslprep.agni` 2) and ~348 read-only `<ref S: Text>` functions across 14 packages (`s3`, `redis`, `spool`, `warp`, `loom`, `cord`, `skein`, `tally`, `smtp`, `sql-table`, `quic`, `sql-odbc`, `sql-wire`, `yaml`), relying on existing `&String` → `StringView` contextual coercion (`checker.cpp:18969-19005`).
- **`AS-18` (`sql-wire` scoped `defer`):** Applied narrowly scoped `defer self.end_call();` in `packages/sql-wire/src/pg/conn.agni` across `exec_simple_internal`, `execute` (loop body), `open_cursor` (inner block), `execute_batch_pipeline`, `copy_in_finish/abort`, `copy_out_next_chunk/drain`, `describe_columns`, `copy_in_send_chunk` (per-iteration), and `copy_in`/`copy_out` (inner block before handle creation); kept `prepare`, `fetch`, `close_cursor`, `wait_notification`, and `mysql`/`tds` explicit for ordering/interrupt hand-off. `sql-wire` check & unit/program tests pass (2+1; **caveat:** no live DB server, so live wire paths were not exercised).
- **`AS-03a`, `AS-03b`, `AS-11`, Phase 3 audit:** Removed `@layout::cb_element` (`AS-03b`, clear `E0801`); retired `gen fn`/`yield` (`AS-03a`, clear `E0901` suggesting `Iterator` with `type Item = ...;`, preserving `yield` as identifier and all `async` coroutine machinery); preserved `params` (`AS-11`, `test_as11_params_regression.py` 4/4 OK, verified zero heap alloc in emitted LLVM IR). Audited and retained `AS-03c` (match guards), `AS-03d` (`reflect c struct`), `AS-09` (`consume self`), and `AS-12`–`AS-16`.

### 7.2 Performance & Implicit-Behavior Investigations (`AS-10`, `AS-17`, `AS-19`)
- **`AS-10` (`std_snapshot`):** On rebuilt `HEAD` `92656fe43`, `std_snapshot` hits cleanly (`std_snapshot_hit = 1`, hydrating 50–59 stdlib units in ~15 ms and cutting `resolve_and_typecheck` from 375 ms → 49 ms). Historical `std_snapshot_hit = 0` came from `--no-incremental`/`decl_only_std`/cold-cache/daemon-warm-hit (`src/main.cpp:2056, 2857`). Residual optimization targets identified: `agni build`+`redis` still checks `std_bodies_checked = 27` (`pkg_snapshot_hits = 0`), spends 422–556 ms in `load_modules`, and streams 1.87 MiB reused objects (`object_digest_hits = 0`).
- **`AS-17` (Incremental link latency):** Historical `970 ms` link was host contention (reproduced: busy host `2,082 ms` vs quiet host `39.3 ms` on the same binary; `agni`+`redis` quiet host `171–233 ms`). `--debug=none` (`52.2 ms`) vs default PDB + `capture_linker` (`39.3 ms`) proves the `windows-debug-link.md` affinity cap is **not** the bottleneck — retained intact. `--verify-incremental` passed separately.
- **`AS-19` (Implicit behavior audit):** Full source-cited matrix separating compile-time-only inference from runtime-executing coercions/calls (`Deref`/`DerefMut` 8-step cap, view coercions, `ops::*`, fat-pointer casts). Empirical scan found **0** `Deref`/`DerefMut` impls across all 25 packages and `vortex-crux`, and only **7** in `stdlib` (`Reverse`, `Cleansing`, `Failing`, `Counting`, `MutexGuard`, `RwLockReadGuard`, `RwLockWriteGuard`). Instrumented `try_deref_step` in an isolated scratch build of `02e3c7267` (verified via synthetic `main::Box1` 1-hop positive control): measured **0** resolved implicit `Deref` hops across the Windows-target `stdlib` check and **25/25** `clynx-packages` `agni check` runs. Retained `max_deref_steps = 8`.

### 7.3 `AS-20` Everyday Benchmark Suite: Phase 0 vs Phase 4 (`benchmarks/everyday/`)
25 deterministic everyday Agni programs (`programs/01..25_*.agni`, `expected_outputs.json`, `run_suite.py`; 5 reps, `O0 --no-daemon --no-incremental`; 25/25 build, run, and match outputs deterministically in both baselines):

| Metric | Phase 0 (`baseline_phase0.json`) | Phase 4 (`baseline_phase4.json`) | Delta / Notes |
|---|---:|---:|---|
| Programs passing | 25 / 25 | 25 / 25 | Deterministic across 5 reps |
| Total LOC / `move` / `from` / `unsafe` / `@` | 721 / 9 / 1 / 0 / 0 | 721 / 9 / 1 / 0 / 0 | Unchanged |
| Explicit `discard` count | 30 | **26** | **-13.3%** (4 `W0938` cleaned in `10_collections_map_list`, `23_threads_atomics`) |
| `09_slice_ops` empty slice | `let empty_arr: i32[0] = []; &empty_arr[..]` | `slice::empty<i32>()` | `AS-07` |
| `06_unicode_text` call & compiler counters | `is_nfc(composed.view())` · 244 inst / 86 std bodies | `is_nfc(&composed)` · **241 inst / 73 std bodies** | `AS-08` (**-3** instances, **-13** std bodies checked) |
| `17_sql_params_args` + `18_sql_query_rows` | 1,223 inst / 421 std bodies | 1,223 inst / 421 std bodies | `AS-11` (`params` kept; 0 regression) |
| Median binary size | 312,832 B | **312,832 B** | **0 B** regression |
| Median build wall / sum run wall* | 728.4 ms / 2.62 s | 388.6 ms / 2.22 s | *Host-load caveat: Phase 0 ran concurrently with sibling builds; use deterministic counters & binary size for matched comparisons.* |

### 7.4 Historical release candidate report (`matched_ab_rc.json`, 2026-12-16)
- **Commit pairs:**
  - `cairn`: pre-roadmap `92656fe4305f9be433d6fb9178cf82942622f32f` (`92656fe43`) → roadmap `02e3c7267edaf57a511a6e7f9106d928346ecf3c` (`02e3c7267`) → RC working tree (`build-release\agnic.exe` `0.5.0-prototype`, `19,928,064 B`).
  - `clynx-packages`: `1ddbcbfe9b8a35734648805dc3492ed06f7ef9c6` (`1ddbcbfe9`) + RC working tree (41 modified + `scripts/{check_pins_and_locks,test_check_pins_and_locks}.py`).
  - `vortex-crux`: `902e52f9424b0d59de75c4823760e78db64365d8` (`902e52f94`, untouched older pin; migration outside this RC).
- **Matched RC benchmark scope ([matched_ab_rc.json](../../benchmarks/everyday/matched_ab_rc.json)):**
  - **Incremental 3-way A/B (2 reps + 1 warmup, `O0`/`O2`, daemon on/off, `clean`/`warm`/`priv_edit`/`pub_edit`/`new_inst`):** `rc_final` medians: `O0_nodaemon` `clean 107.8ms`, `warm 20.6ms`, `priv_edit 86.7ms` (vs `pre_roadmap 129.6ms`), `pub_edit 86.9ms`, `new_inst 82.0ms` (peak RSS `15.9 MiB` clean vs `17.7 MiB`); `O0_daemon` `warm 16.8ms`, `priv_edit 91.7ms` (RSS `12.9 MiB` vs `14.2 MiB`); `O2_daemon` `warm 13.2ms`, `priv_edit 80.1ms` (RSS `12.7 MiB` vs `14.7 MiB`). Separate `--verify-incremental` on `rc_final` passed **10/10** (`clean`, `warm`, `priv_edit`, `pub_edit`, `new_inst` at both `O0` and `O2`). *(Note: `WorkScope` fix in `src/checker.cpp:31147` now accounts parallel body checks, raising `std_bodies_checked` in `paired_idiomatic` from underreported `73` to accurate `1,186`/`1,226`.)*
  - **Paired idiomatic 3-way A/B (2 reps + 1 warmup, `O0`/`O2` `--no-daemon`):** `06_unicode_text` (`AS-08`) `instances_requested` `888 → 883` (**-5**), `instances_created` `244 → 241` (**-3**), binary size `444,928 B → 444,416 B` (**-512 B** at `O0`) and `309,760 B → 308,224 B` (**-1,536 B** at `O2`); `09_slice_ops` (`AS-07`) `267,264 B → 268,288 B` (`O0`, `+1,024 B`, `slice::empty<i32>()`), `209,408 B → 209,408 B` (**0 B** at `O2`).
  - **25/25 `rc_final` everyday verification (`run_suite.py --verify-only`):** 25/25 build, run, and match `expected_outputs.json`; `O0 --no-daemon --no-incremental` `sum_build_median_ms = 10,560.5 ms`, `median_build_ms = 296.8 ms`, `sum_run_median_ms = 1,889.9 ms`, `median_binary_size_bytes = 312,832 B`.
  - **Inconclusive scope:** The full 3-way `everyday_common_source` multi-rep wall-time loop (`O0`/`O2` × daemon on/off × 25 programs × 3 compilers) was **cancelled mid-run per user directive** (`Inconclusive` for 3-way everyday wall-time deltas).
- **Final RC verification gates:**
  - **Compiler & stdlib (`cairn`):** `as03-dead-surface`, `as04-lint-and-fix`, `as07-empty-slice`, `as11-params-regression`, `llvm-sink`, `lowering-escapes`, `diagnostic-index`, `diagnostic-index-links`, `lang-item-inventory`, `7/7` `conformance-smoke`, `manual-doctest-{0,1,2,3,selftest}` (`5/5`), `manual-site` (`9/9`), `doc-examples-std` (`1/1`), `lc4-safety-lint` (`1/1`), `l10-7-cancellation` (`1/1`), `gen_features.py --check`, `gen_diagnostic_index.py --check`, `gen_std_index.py --check`, `check_doc_links.py`, and migration snippets (`AS-03a`/`04`/`05`/`06`/`07`/`08`) all **PASS**. (`l5-7-driver-decoupling` is env-blocked when standalone `agni-packages` path env is unset.)
  - **Packages (`clynx-packages`):** `43/43` manifests (25 root + 17 locked nested `--locked --offline` + `seam/examples/notes_app`) pass `agni check`, `agni check --lint`, and `agni test` (`221` unit + `133` program tests, `0` fail, `0` skip); `check_pins_and_locks.py` (`43` manifests / `42` locks) and `test_check_pins_and_locks.py` (`5/5`) pass; `AS-18` `sql-wire` passes `8/8` unit (7 PG `FakePgStream`+`fake_wait_hook` traces + 1 TDS) + `2/2` program tests (**mock/unit coverage only — live PG/MySQL/MSSQL DB servers unavailable**); `AS-05` `seam` retains 9 `W0930` assertions (**Blocked** on `macos-arm64` `E0110`).

The earlier approval is withdrawn. It preceded confirmation of the stale API consumers and the completed Linux run.

## 8. Local RC follow-up

**Hold Agni 0.5.0 and agni-packages 0.2.0.** The candidates are uncommitted descendants of `7e6c7ffe95545073114dcb1d32744cc09d5adb11` and `fa639cab78ffa3be564b30c784610527bc043439`. Both GitHub default branches matched those bases at inspection. [Linux run 49710006245](https://github.com/willramanand/agni/actions/runs/49710006245) tested the Agni base. Clang 23.1.7 failed 14 of 132 tests and 23.1.6 failed 12 of 132. No hosted result covers the local changes.

### Consumers and package integrity

The initial 133 calls plus 14 embedded ArrayList calls were migrated. Six synchronous SQL tests failed before the changes and the async test skipped before compiling. All seven methods passed explicitly against the updated sources. A separate offline build now covers 13 fixtures and six benchmarks using local package source plans. Four additional embedded LocalDB programs compiled with live startup disabled. A retired call injected into the PG/MySQL fixture failed with E0100. The guide now distinguishes `Connection.prepare(sql)`, existing parameter slices and typed trailing arguments.

Excluding comments, SQL `params` declarations grew from 55 at `92656fe43` (25 connection, 24 async, 6 pool) to 64 at `7e6c7ffe9` and in the local candidate (29, 28, 7). This remains a retained design.

Deleting Rhift's lock was accepted by both original validators. Both now reject it. The 43 manifests include 42 locked projects, 47 local dependencies, 123 path rows and 90 edges. Two locked offline resolver runs preserved all 42 files. Nine static tests and 19 tests with the pinned resolver passed. The missing-binary control failed. The package workflow checks both modes before publication. Local packaging covered 27 archives, 19 path rewrites and a fresh consumer twice. No publishing job ran.

### Safety and driver results

| Input | W0930 | W0933 | W0938 |
|---|---:|---:|---:|
| stdlib, Windows x64 | 0 | 2 | 417 |
| stdlib, Linux x64 | 0 | 2 | 333 |
| stdlib, macOS arm64 | 0 | 2 | 334 |
| 25 Windows package roots | 0 | 0 | 0 |
| 18 Windows nested projects | 1 | 0 | 86 |

The stdlib counts cover 282 entry files per target, deduplicated by file, location and code. The union is 0/2/446. Seam storage and tasks passed 24 focused trait checks across three targets and four configurations. The negative control rejected a pointer with E0863. Full desktop macOS checks still encounter E0110 in the platform, clock and Vulkan dependencies. Keep Rhift's conditional `CapiRegistry` assertion pending equivalent target evidence. These target checks provide no native macOS execution.

The release `PgConn` stores a native socket without trace hooks. The test build uses owned state in the same driver paths. Seven deterministic traces passed. A matched Windows x64 layout probe measured 1,736 B before and 1,688 B after. Live PostgreSQL, MySQL and SQL Server passed 17 cases each via native and ODBC drivers, including immediate reuse after cancellation and timeout. SQLite passed 15 cases and skipped two inapplicable cases. Total 117 passed and 2 skipped. ODBC session commands and savepoints now preserve session scope. SQL benchmarks agreed across 39 remote and 12 SQLite workloads. These are functional checks. Throughput, tail latency, allocation, copy and async frame costs remain unverified.

### Focused public signature edits

The original two-sample report remains in section 7.4. A new two-module workload in [incremental.py](../../benchmarks/everyday/incremental.py) calls a private helper, changes a public parameter and its caller together, then introduces a second generic type. Each case executes the binary and checks the returned value. The new source differs from the earlier workload, so only the within-run comparisons are controlled. The harness rotates order, uses isolated cache and daemon identities, and runs with one worker. Clean checks have their own cache. No stdlib imports are involved.

Windows x64, Clang 23.1.1 Release tools, one warm-up and ten measured repetitions per mode. Times are medians in ms. The paired difference is the median of candidate minus first implementation within each repetition. The interval uses 2,000 paired bootstrap resamples.

| Mode | Pre-roadmap | First | Reviewed RC | Candidate | Paired difference | 95% interval | Candidate max |
|---|---:|---:|---:|---:|---:|---:|---:|
| O2 direct | 85.92 | 81.56 | 83.07 | 84.65 | +3.17 | +1.35 to +9.55 | 100.52 |
| O2 daemon | 87.01 | 85.06 | 87.24 | 91.78 | +2.76 | −4.54 to +11.56 | 105.59 |
| O0 direct | 85.04 | 80.74 | 79.72 | 79.94 | −0.84 | −4.94 to +7.79 | 94.99 |
| O0 daemon | 96.44 | 95.55 | 90.21 | 91.18 | −2.95 | −24.84 to +11.63 | 135.79 |

A separate 30-pair O2 direct run produced 82.10, 82.92 and 82.68 ms for first, RC and candidate. Candidate IQR was 5.07 ms and the worst sample was 116.22 ms. The paired candidate delta was +0.58 ms (95% interval −1.20 to +2.02). The earlier large shift did not repeat consistently. The upper bound still exceeds 1%, so F4 is inconclusive. The three builds each checked four bodies, ran four borrow checks, created one instance and recomputed three partition keys. Median first-to-candidate stages were 10.02 → 9.95 ms for metadata, 31.85 → 31.79 ms for linking and 11.60 → 11.66 ms for code generation. No extra dependency work was identified. The earlier WorkScope attribution correction is separate.

Direct incremental verification matched clean builds in ten cases. Ten daemon-built executions agreed with clean direct executions. Both daemon profiles recorded resident program hits for all ten private edits and new instances and none for public edits. This comparison checks executable behavior. No binary-equivalence claim is made for daemon mode. The cancelled exhaustive timing sweep was excluded.

### Integrated verification limits

Windows Fast initially discovered 262 cases, with 254 passes, seven failures and one missing editor dependency. The seven failures subsequently passed in targeted reruns. After installing the editor dependencies, the grammar check failed on the same 80 named Tree-sitter inputs as the RC. The candidate gated 1,052 sources and the RC gated 1,053. Both TextMate runs reported 19 problems. This existing gate remains open. Fixes included using the configured toolchain, resolving both compiler cache layouts, snapshotting values before lazy defer, correcting the module suffix used by reserved-root tests, and reusing storage during immediate integer field reads. The aggregate stress test still requires all 15 deferred calls to share the same result slot. The two targeted Windows runs passed 17/17 and 15/15, including AS-03, AS-04, AS-06, AS-07, AS-11 and manual checks. These overlap with Fast. All 25 everyday outputs matched on the final toolchain.

A native WSL Linux x64 subset on an intermediate build passed 11/16 initially. Fixing the jobs source plan and resolving the literal path to the sleep executable restored the thread sanitizer and block-on checks. The race positive control reported exit 66 and nine clean stress runs passed. The Linux contract-card assertion for mutex blocking, migration timeout and incremental LSP timeout remain open. A complete final Linux run, the full Windows suite, broader sanitizer and ABI coverage, native macOS and Vortex verification remain outstanding. These are release blockers, independent of the retained design decisions.
