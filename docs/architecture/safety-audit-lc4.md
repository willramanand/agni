# LC4 Trust Audit & `/// SAFETY(<class>)` Inventory

> Status — implemented. Reviewed at `90374994f`.

Tooling, index regeneration, and initial stdlib audit complete for LC4 Part 1; tagging the
remaining `stdlib/std` sites proceeds in LC4 Part 2. See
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
- Enforcement split (until LC4 Part 2 finishes tagging `stdlib/std/**`):
  - **User packages**: active under `clynxc check --lint` / `clynx lint` as warning `W0932` (and
    rejected under `--deny-warnings`).
  - **Shipped `std`**: opt-in via `CLYNX_STD_SAFETY_LINT=1` (or `CRUX_STD_SAFETY_LINT=1`) so
    `clynxc check <std_file> --lint --deny-warnings` enforces `W0932` on `std` without breaking
    existing CI `--lint` checks on untagged `stdlib/std` modules prior to LC4 Part 2.

## 2. Stdlib Recount (`89336185a` Baseline vs `90374994f`)

All code scans strip `//` and `/* ... */` comments and string/char literals across
`stdlib/std/**/*.cx`.

### 2.1 `impl unsafe` Opt-Ins

| Metric | Baseline (`89336185a`, SC §1/§9) | Current (`90374994f`) | Delta |
|---|---:|---:|---:|
| Naive `impl unsafe` code lines | 173 | 111 | -62 (-35.8%) |
| Lines with any `unsafe <Trait>` clause (incl. compound `impl ...`) | — | 119 | — |
| Total `unsafe <Trait>` opt-in clauses | 173 (`100 Transfer`, `58 Share`, `15 ReloadSafe`) | 134 (`70 Transfer`, `45 Share`, `12 ReloadSafe`, `6 Allocator`, `1 Interface`) | -39 (-22.5%) |
| Opt-in lines with nearby `SAFETY` prose | — | 20 / 119 (16.8%) | — |
| Opt-in lines with `/// SAFETY(<class>)` | 0 | 0 | 0 |

Top modules holding current `unsafe <Trait>` opt-in lines (`119` lines / `134` clauses):
- `collection/*`: 35 lines (containers & iterators — `M1` `owner` / `M2` `immutable` candidates)
- `sql/*`: 15 lines (`async_sql`, `wire`, `pool`, `mysql`, `sqlite`, `odbc`)
- `sync/*`: 12 lines (`AtomicShared`, `AtomicWeak`, `Ring`, `Mutex`, `MutexGuard`, `Once`, `RwLock`)
- `http/*`: 8 lines (`client`, `h2`, `h3`, `message`, `server`, `websocket/transport`)
- `memory/*`: 7 lines (`Arena` + 6 `impl unsafe Allocator` adapters/core `Heap`)
- `net/*`: 7 lines (`tls`, `quic/tls`, `quic/engine`)
- `crypto/*`, `diag/*`, `os/*`: 5 lines each (including `os/windows/com.cx` `impl unsafe Interface`)
- `jobs.cx` (3), `task/*` + `task.cx` (4), `thread.cx` (2), `atomic.cx` (1), `context.cx` (1), `io/stdio.cx` (1)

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
| Blocks with `/// SAFETY(<class>)` | 0 | 0 | 0 |

Heuristic classification across the `1,832` code blocks in `stdlib/std`:

| Class | Heuristic Count | Share | Primary Modules |
|---|---:|---:|---|
| `ffi` | 960 | 52.4% | `sys/*`, `net/*`, `crypto/*`, `sql/*`, `os/*`, `http/*`, `compress/*` |
| `raw-rw` | 610 | 33.3% | `collection/*`, `slice.cx`, `string*`, `memory/*`, `http/*` |
| `pun` | 97 | 5.3% | `encoding/*`, `crypto/*`, `net/*`, `ffi*` |
| `alloc` | 70 | 3.8% | `memory/*`, `collection/*`, `task/*` |
| `parts` | 49 | 2.7% | `slice.cx`, `string*`, `collection/*` |
| `sync` | 31 | 1.7% | `sync/*`, `task/*`, `jobs.cx`, `thread.cx`, `atomic.cx` |
| `init` | 15 | 0.8% | `collection/*`, `memory/*` |

Why blocks increased slightly (`1,798 -> 1,832`, `+34`): L10.2, L10.6a, and L10.11b-d added
executor/futex parking, `blocking::Pool`, `jobs::Handle`, async DNS, and sync channels (`task/*`,
`task.cx`), partially offset by L5.6 wrapper consolidation.

## 3. LC4 Part 2 Execution Checklist

1. Tag all `134` explicit `unsafe <Trait>` opt-in clauses and migrate remaining `collection/*` `M1`
   containers after `Unique<T>` (`LC5`).
2. Tag all `1,832` `unsafe { ... }` blocks across `stdlib/std/**/*.cx` using `/// SAFETY(<class>):`
   and audit `M7` / `alloc` / FFI boundaries (`mysql/conn.cx`, `BlockingOp`, `Erased*`).
3. Flip `CLYNX_STD_SAFETY_LINT` behavior to unconditional for `shipped_std` under `--lint` / CI.
