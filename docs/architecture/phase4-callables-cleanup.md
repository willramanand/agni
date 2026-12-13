# Phase 4 Callables & Cleanup — L7.8, L7.11, and L-DX.4

> Status — implemented. Reviewed at `17d99c1ec`.

## 1. L7.8 — Move-Capture Inference (`src/checker.cpp`, `src/borrowing.cpp`)

Under D4.3 (`M1` + `M2`), closures infer by-value/move capture cleanly while keeping outer moves visible (`N4`) and refusing silent local-copy mutation:

- **M1 (body move)**: When a closure body consumes a captured non-reference variable (via `move x`, `move x.f`, calling an `own FnOnce` / `F: FnOnce` value, or forwarding into a nested `[move x]` literal) without explicit `[move x]`, `closure_value` promotes the capture to `moved` (`inferred_capture = true`). Post-capture uses of the outer variable report `E0201` with related span note `"moved here (inferred move capture)"`.
- **M2 (copyable in owning context)**: Inside `new fn ..`, an unmutated `Copy` capture (`!contains_borrow()`) is inferred copied by value (`moved = true`), removing manual `[move k]` boilerplate. If the body mutates that `Copy` capture without writing `[move k]`, `closure_value` rejects it with `E0207` (`storage.boxed-capture`) so an outer mutation is never silently redirected to a private copy.

## 2. L7.11 — `consume self;` (`src/parser.cpp`, `src/checker.cpp`, `src/borrowing.cpp`, `src/lowering/statements.cpp`)

Under D4.5 and X2 (`let T { .. } = move self`), `consume self;` ends an owned by-value `self` struct receiver explicitly inside its defining module:

- **Restrictions**: Allowed only in a method on a struct in its defining module with an owned by-value `self` receiver (`!reference() && Named`). Rejected outside the defining module (`E0208` / `E0206`), on borrowed receivers (`E0102`), with active loans on `self` (`E0202`), with unconsumed linear or result fields (`E0208` / `E0301`), or when `self` was already moved/consumed (`E0201` / `E0203`).
- **Cleanup & Rollback (X5 / X7)**: Lowered through `Stmt::Discard` with `destructure_end = true` (`destructured_drop`), disabling the outer type's destructor flag while dropping any remaining initialized fields once in reverse field order. Early returns / error paths prior to `consume self;` keep `self` active and run the outer destructor (rollback) once.

## 3. L-DX.4 — Capture-Free `own Fn` (`src/checker.cpp`, `src/lowering/expressions.cpp`, `src/lowering/module.cpp`)

- Function items, capture-free closure literals (`fn(a) => ...`), `new fn []` / `new fn(...)` capture-free closures, and `fn(..)` pointers coerce to `own Fn` / `own FnMut` / `own FnOnce` without dummy captures or heap allocation.
- Static function items and capture-free closure literals emit a `{ null, crux_vt$crux_fnstatic$<sym> }` fat pointer (`size = 0`, null drop glue) calling a thin `crux_fnstatic$*` thunk; `release_owned_closure` skips `crux_deallocate` when `size == 0`, guaranteeing zero heap allocations (`crux_allocate` count == 0).
