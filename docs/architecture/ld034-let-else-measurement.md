# LD-034: Nested `match` Measurement & `let-else` Deferral Evidence

> Status — accepted. Reviewed at `f4f03f44e`.

## Decision Summary (D4.4, LD-034)

`let-else` remains **deferred** until Result adapters (`L7.5`, `stdlib/std/result.agni`) are adopted and remaining nesting is re-evaluated. Under `LD-034`, any future `let-else` proposal must require:

1. A **diverging** `else` branch (`return`, `break`, `continue`, or `never`).
2. **Equivalent exit cleanup** (`defer` LIFO runs, RAII drops, linear consumption rules, and borrow release) matching the corresponding `match` / `if let` lowering.

## Corpus & Methodology

Measured across all `.agni` source files in three corpora at `f4f03f44e` (comments and string literals stripped; brace-balanced tracking of `match <scrutinee> { ... }` and `if let <bind> = <expr> { ... }`):

- `stdlib/std`: **313** `.agni` files
- `tests/ergonomics/scenarios`: **49** `.agni` files
- `agni-packages/packages` (read-only external package corpus): **325** `.agni` files

Each `match` is classified by top-level arm shape:
- **`Result`**: arms match `ok(...)` / `err(...)`.
- **`Option`**: `match` arms inspect `null` (note: idiomatic Agni `Option` unwrapping primarily uses `if let`, counted separately).
- **`Enum/Other`**: domain enums, integers, or wildcard matches.

A `Result` match is counted as **eliminable by L7.5 Result adapters (`std::result`) + `try`** when it matches one of the 8 sealed adapters without altering control-flow or hidden allocation (`LD-016`):
- `is_ok()` / `is_err()` — both arms return boolean literals.
- `ok()` / `err()` — extracts one variant into `T?` / `E?` and yields `null` on the other.
- `unwrap_or(default)` / `unwrap_or_else(f)` — returns the `ok` payload directly or computes a non-diverging fallback value from `err`.
- `map_err(f)` / `or_err(e2)` (standalone or combined with `try`) — keeps `ok` intact (either returning `ok(v)` or binding `v` for the remainder of a linear continuation block) while `err` returns `err(...)` directly.

## Before vs After L7.5 Result Adapters

### 1. Overall `match` and `Result` Reduction

| Corpus | Files | `if let` (`Option`) | `match` Total (Before) | `Result` `match` (Before) | `Option` `match` | `Enum/Other` `match` | Eliminable via L7.5 (`Result`) | `match` Total (After) | `Result` `match` (After) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `stdlib/std` | 313 | 2,453 | 3,131 | 2,045 | 21 | 1,065 | **1,087** (53.2%) | 2,044 (-34.7%) | 958 |
| `tests/ergonomics/scenarios` | 49 | 17 | 41 | 25 | 0 | 16 | **3** (12.0%) | 38 (-7.3%) | 22 |
| `agni-packages/packages` | 325 | 4,227 | 4,335 | 3,727 | 6 | 602 | **788** (21.1%) | 3,547 (-18.2%) | 2,939 |

### 2. Nested `match` Counts (`Result` / `Option`)

| Corpus | Metric | Before L7.5 | After L7.5 | Reduction |
|---|---|---:|---:|---:|
| `stdlib/std` | `match` nested inside `match` (all) | 433 | 383 | -11.5% |
| `stdlib/std` | `Result`/`Option` `match` nested inside `match` | 162 | 117 | **-27.8%** |
| `stdlib/std` | `match` nested inside `match` or `if let` (all) | 648 | 523 | -19.3% |
| `stdlib/std` | `Result`/`Option` `match` nested inside `match` or `if let` | 304 | 183 | **-39.8%** |
| `stdlib/std` | All `Result`/`Option` (`match` + `if let`) inside `Result`/`Option` | 717 | 609 | -15.1% |
| `tests/ergonomics/scenarios` | `match` nested inside `match` (all / `Result`/`Option`) | 3 / 1 | 3 / 1 | 0.0% |
| `tests/ergonomics/scenarios` | `match` nested inside `match` or `if let` (all / `Result`/`Option`) | 5 / 3 | 5 / 3 | 0.0% |
| `tests/ergonomics/scenarios` | All `Result`/`Option` (`match` + `if let`) inside `Result`/`Option` | 4 | 4 | 0.0% |
| `agni-packages/packages` | `match` nested inside `match` (all) | 454 | 418 | -7.9% |
| `agni-packages/packages` | `Result`/`Option` `match` nested inside `match` | 325 | 289 | **-11.1%** |
| `agni-packages/packages` | `match` nested inside `match` or `if let` (all) | 1,350 | 1,208 | -10.5% |
| `agni-packages/packages` | `Result`/`Option` `match` nested inside `match` or `if let` | 1,140 | 998 | **-12.5%** |
| `agni-packages/packages` | All `Result`/`Option` (`match` + `if let`) inside `Result`/`Option` | 2,630 | 2,498 | -5.0% |

### 3. Remaining Nested `Result`/`Option` `match` Breakdown

Inspecting the **183** (`stdlib/std`), **3** (`tests/ergonomics/scenarios`), and **998** (`agni-packages/packages`) nested `Result`/`Option` `match`es that remain after L7.5 adapters splits them into two groups:

1. **Diverging non-`err(...)` exits (`let-else` shape)**:
   - `stdlib/std`: **95** nested `Result`/`Option` sites (e.g., `continue`/`break`/boolean `return` in loops or non-failing functions).
   - `tests/ergonomics/scenarios`: **1** site (`s23_asset_loading/main.agni:64`, `fn main(): i32` returning `101` on asset load failure while nesting a cache check inside `ok(h)`).
   - `agni-packages/packages`: **284** nested `Result`/`Option` sites (predominantly sample binaries / CLI entrypoints like `rhift/samples/lit_shadow_3d/src/main.agni:1202-1238` returning integer exit codes after logging to `stderr`, plus loop `continue` / `break` guards).
2. **Multi-branch logic where both arms perform distinct non-trivial work** (**88** in `stdlib/std`, **2** in `tests/ergonomics/scenarios`, **714** in `agni-packages/packages`):
   - Inspecting error kinds (`match e.kind { .not_found => ..., _ => return err(...) }`, e.g., `stdlib/std/archive/path.agni:271, 284, 440`), logging/recording diagnostics in both arms, retrying/fallbacks with state updates, or branching on domain `enum` payloads. Neither `Result` adapters nor `let-else` remove these because both outcomes require multi-statement logic.

## Findings & Recommendation

- **`std::result` absorbs over half of library `Result` boilerplate**: In `stdlib/std`, **53.2%** of `Result` matches and **39.8%** of nested `Result`/`Option` matches are pure `map_err` / `or_err` / `unwrap_or*` / `is_ok` / `ok` / `err` patterns already handled cleanly by `try` + `std::result` without adding new syntax.
- **Consumer package nesting is concentrated in non-`fails` entrypoints and `if let` chains**: `agni-packages/packages` drops fewer nested `Result` matches directly (-12.5%) because CLI/test samples return `i32` exit codes or `void` instead of `fails E`, leaving `284` diverging non-`err` nested `Result`/`Option` sites (alongside `2,498` nested `Result`/`Option` blocks dominated by `if let`).
- **Deferral confirmed (`LD-034`)**: Keep `let-else` deferred for now. Revisit only after L7.5 (`std::result`) and L5.6 std error consolidation land in `stdlib/std` and packages, using the post-migration count of diverging non-`err` nested sites (`95` in std, `284` in packages) to judge whether `let-else` justifies parser/lowering complexity under the diverging-`else` + exit-cleanup invariant.
