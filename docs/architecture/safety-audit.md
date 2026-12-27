# LC4 Trust Audit & `/// SAFETY(<class>)` Inventory

> Status — implemented. Reviewed at `d209485ea`.

All `stdlib/std` trust boundaries are now tagged (LC4 Part 1 + Part 2 complete) with `/// SAFETY(<class>): ...` (`0` `W0932` across `windows-x64`, `linux-x64`, and `macos-arm64` under `AGNI_STD_SAFETY_LINT=1`) and enforced by the regression gate in `tests/test_lc4_safety_lint.py`. See
[structural-capabilities.md](structural-capabilities.md) §9 and
[language-simplification-roadmap.md](language-simplification-roadmap.md).

## 1. Lint & Class Contract (`W0932`)

Implemented in `src/lint.cpp` (`W0932`, rules `safety.missing-tag` and `safety.invalid-tag` in
`src/diagnostic_rules.hpp` and `src/diagnostic_index.inc`):

- Every active `unsafe { ... }` block (`Stmt::Block` with `unsafe_block`) and every active
  explicit `impl unsafe <Interface>` opt-in (`ConformanceDecl::unsafe_marker`) must carry a `///`
  doc comment directly above it matching `/// SAFETY(<class>): ...`.
- Accepted `<class>` tags:
  - Block / contract classes (SC §9): `owner`, `immutable`, `sync`, `handle`, `confined`,
    `carried`, `ffi`, `init`, `pun`, `raw-rw`, `parts`, `alloc`
  - Audit opt-in aliases: `M1`–`M7`
- Legacy two-slash `// SAFETY: ...` comments, untagged `/// SAFETY: ...`, empty `/// SAFETY()`,
  and unknown class names are flagged with `W0932`.
- Enforcement split:
  - **User packages**: active under `agnic check --lint` / `agni lint` as warning `W0932` (and
    rejected under `--deny-warnings`).
  - **Shipped `std`**: opt-in via `AGNI_STD_SAFETY_LINT=1` (or `CRUX_STD_SAFETY_LINT=1`) so
    `agnic check <std_file> --lint --deny-warnings` enforces `W0932` on `std` cleanly at `0`
    diagnostics across all `stdlib/std/**/*.agni` files (`tests/test_lc4_safety_lint.py` strict
    stdlib gate).

## 2. Stdlib Recount (`89336185a` Baseline vs `90374994f`)

All code scans strip `//` and `/* ... */` comments and string/char literals across
`stdlib/std/**/*.agni`.

### 2.1 `impl unsafe` Opt-Ins

| Metric | Baseline (`89336185a`, SC §1/§9) | Current (`90374994f`) | Delta |
|---|---:|---:|---:|
| Naive `impl unsafe` code lines | 173 | 111 | -62 (-35.8%) |
| Lines with any `unsafe <Trait>` clause (incl. compound `impl ...`) | — | 119 | — |
| Total `unsafe <Trait>` opt-in clauses | 173 (`100 Transfer`, `58 Share`, `15 ReloadSafe`) | 134 (`70 Transfer`, `45 Share`, `12 ReloadSafe`, `6 Allocator`, `1 Interface`) | -39 (-22.5%) |
| Opt-in lines with nearby `SAFETY` prose | — | 20 / 119 (16.8%) | — |
| Opt-in lines with `/// SAFETY(<class>)` | 0 | 119 / 119 lines (`134 / 134` clauses, 100%) | +134 |

Top modules holding current `unsafe <Trait>` opt-in lines (`119` lines / `134` clauses):
- `collection/*`: 35 lines (containers & iterators — `M1` `owner` / `M2` `immutable` candidates)
- `sql/*`: 15 lines (`async_sql`, `wire`, `pool`, `mysql`, `sqlite`, `odbc`)
- `sync/*`: 12 lines (`AtomicShared`, `AtomicWeak`, `Ring`, `Mutex`, `MutexGuard`, `Once`, `RwLock`)
- `http/*`: 8 lines (`client`, `h2`, `h3`, `message`, `server`, `websocket/transport`)
- `memory/*`: 7 lines (`Arena` + 6 `impl unsafe Allocator` adapters/core `Heap`)
- `net/*`: 7 lines (`tls`, `quic/tls`, `quic/engine`)
- `crypto/*`, `diag/*`, `os/*`: 5 lines each (including `os/windows/com.agni` `impl unsafe Interface`)
- `jobs.agni` (3), `task/*` + `task.agni` (4), `thread.agni` (2), `atomic.agni` (1), `context.agni` (1), `io/stdio.agni` (1)

Why opt-ins decreased since `89336185a`:
1. **LC4a** (`0424dc136`, `8e1c23815`): wrapped `ResponseBody` fields and deleted `h2`/`h3` `impl unsafe Transfer`.
2. **LC3 / LC6** (`fe9415c29`, `9333f7212`): replaced phantom raw-pointer fields in `sql/async_sql` and `task/reactor` with `impl not Share`, deleted forced `impl unsafe Transfer` overrides, and deleted redundant opt-ins (`fixed_bit_set`, `store`, `pg/conn`, `tds/conn`).
3. **L5.6** (`09e52ddf8`): deleted duplicate internal wrappers (`SqlCancel`, `AsyncIoResult`, `AsyncTlsResult`).

Note: Once `Unique<T>` lands (LC5 / LC4 Part 2), `collection/*` (`ArrayList`, `Deque`, `Map`, `OrderedMap`, `OrderedSet`, `SmallList`, `InlineList`, `Frozen*`, `Store` — 35 lines) should shrink substantially by deriving capabilities structurally through `Unique<T>`.

### 2.2 `unsafe { ... }` Blocks

| Metric | Baseline (`89336185a`, A3 p03) | Current (`90374994f`) | Delta |
|---|---:|---:|---:|
| Total `unsafe { ... }` blocks in code | 1,798 | 1,832 | +34 (+1.9%) |
| Blocks with nearby `SAFETY` text | 356 (19.8%) | 353 (19.3%) | -3 |
| Blocks with `/// SAFETY(<class>)` | 0 | 1,832 / 1,832 (100%) | +1,832 |

Actual verified `/// SAFETY(<class>)` tag distribution after LC4 Part 2 (`144` `.agni` files with unsafe code; `1,966` total class tags across `134` opt-in clauses and `1,832` blocks, `0` invalid, `0` missing, and `0` `W0932` across `185` files × `3` targets = `555` compiler checks):

#### 2.2.1 `impl unsafe <Trait>` Opt-In Clauses (`134`)

| Class | Count | Primary Patterns |
|---|---:|---|
| `owner` | 54 | Owning containers (`collection/*`, `Mutex`, `RwLock`, `Once`, `Ring`, `Arena`, `net/*`) |
| `immutable` | 24 | Read-only shared tables/buffers (`FrozenMap`, `FrozenSet`, `Bstr`, `sql/*`, `crypto/*`) |
| `sync` | 23 | Atomics, `OutLock`, `ParkTable`, `PoolState`, lock guards (`sync/*`, `jobs`, `atomic`, `io/stdio`) |
| `handle` | 12 | Refcounted/OS handles (`AtomicShared`, `AtomicWeak`, `JoinHandle`, `Handle`, `Com`, `sql/*`) |
| `carried` | 11 | Bounded erased listeners & closures (`ErasedMetric`, `ErasedTrace`, `diag/*`, `crypto/*`, `net/*`) |
| `alloc` | 6 | Allocator adapters/core (`Heap`, `AllocRef`, `ByShared`, `Cleansing`, `Failing`, `Counting`) |
| `confined` | 3 | Main-thread / single-thread cells (`MainThread`, `LocalExecutor`, `context`) |
| `ffi` | 1 | `IUnknown impl unsafe Interface` (`os/windows/com.agni`) |

#### 2.2.2 `unsafe { ... }` Blocks (`1,832`)

| Class | Count | Share | Primary Modules |
|---|---:|---:|---|
| `ffi` | 932 | 50.9% | `sys/*`, `net/*`, `crypto/*`, `sql/*`, `os/*`, `http/*`, `compress/*` |
| `raw-rw` | 430 | 23.5% | `collection/*`, `slice.agni`, `string*`, `memory/*`, `http/*`, `sql/*` |
| `pun` | 204 | 11.1% | `net/*`, `crypto/*`, `sql/*`, `sys/*`, `ffi*`, `os/windows/*` |
| `alloc` | 80 | 4.4% | `memory/*`, `collection/*`, `task/*`, `jobs.agni`, `thread.agni` |
| `init` | 58 | 3.2% | `collection/*`, `encoding/csv.agni`, `encoding/toml/typed.agni`, `json/typed.agni`, `sync/once.agni` |
| `sync` | 53 | 2.9% | `sync/*`, `task/*`, `jobs.agni`, `thread.agni`, `atomic.agni`, `io/stdio.agni` |
| `handle` | 33 | 1.8% | `task/*`, `os/windows/com.agni`, `fs/watch.agni`, `process/child.agni`, `dylib*` |
| `parts` | 25 | 1.4% | `collection/*`, `slice.agni`, `crypto/*` |
| `confined` | 11 | 0.6% | `task/local.agni`, `task/reactor.agni`, `thread.agni`, `context.agni` |
| `owner` | 3 | 0.2% | Container backing transfers in `collection/*` |
| `carried` | 3 | 0.2% | Stack-frame closure erasure (`erase_borrowed_once` in `os/windows/service.agni`) and crypto handle callbacks |

### 2.3 M7 / Allocation & Erasure Audit Notes

- `stdlib/std/sql/mysql/conn.agni`: `MySqlConn` mutex-guards codec state (`sync`) and pins `WakeBox.intr` inside heap allocation for cancellation pointer stability (`pun`).
- `stdlib/std/task/blocking.agni`: `BlockingOp<T>` synchronizes state/waker under `Packet<T>.mu` (`sync`), refcounts ownership (`handle`/`alloc`), and joins workers before freeing `PoolState`.
- `stdlib/std/diag/listener.agni`: `ErasedMetric` and `ErasedTrace` construct erased closures solely from `AtomicShared<L>` with `L: Share + Transfer` bounds (`carried`).
- Generic uninstantiated bodies (`encoding/csv.agni`, `encoding/toml/typed.agni`, `json/typed.agni`): audited at source level and tagged (`init`) across every field-offset `Uninit<Self>` initialization and error-unwind drop loop.

Why blocks increased slightly (`1,798 -> 1,832`, `+34`): L10.2, L10.6a, and L10.11b-d added
executor/futex parking, `blocking::Pool`, `jobs::Handle`, async DNS, and sync channels (`task/*`,
`task.agni`), partially offset by L5.6 wrapper consolidation.

## 3. LC4 Part 2 Execution Checklist

1. [x] Tag all `134` explicit `unsafe <Trait>` opt-in clauses (`119` lines, 100%). (Follow-on LC5 `Unique<T>` migration can delete boilerplate opt-ins in `collection/*` once `Unique<T>` lands.)
2. [x] Tag all `1,832` `unsafe { ... }` blocks across `stdlib/std/**/*.agni` using `/// SAFETY(<class>):` and audit `mysql/conn.agni`, `BlockingOp`, and `Erased*` boundaries (`0` `W0932` across `windows-x64`, `linux-x64`, `macos-arm64`).
3. [x] Enforce strict 0-untagged `W0932` stdlib gate in `tests/test_lc4_safety_lint.py` under `AGNI_STD_SAFETY_LINT=1` across all 3 targets + source-level generic-body check (flipping default `--lint` unconditionally once CI/stdlib-only consumers opt in).
