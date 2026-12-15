# Phase 2: Ergonomics & Borrowing Fixes (L-OWN.4b, L-DX.1, L-DX.8, HD-008)

> Status — implemented. Reviewed at `4ebee29a5`.

## Scope Implemented on `swarm/lane-1`

- **L-OWN.4b (D2.6 — Rvalue Field Place & Destructor Safety)**:
  - `src/checker.cpp` (`Checker::member_of_checked_base`): after `dereference(e->args[0])` and `field(...)` validation, when the base expression is not already a place (`!e->args[0]->is_place`), materialize it into an `Expr::Temporary` statement temporary (`is_place = true`), so `member_of_checked_base` marks the field `Expr::Member` as `is_place = true`.
  - `src/checker.cpp` (`Checker::record_partial_move`): also records `Expr::Temporary` roots so moving a noncopyable field out of a materialized rvalue (`move mk().field`) triggers `partial_drop` for remaining fields instead of double-dropping the moved field.
  - `Expr::Temporary` in `src/borrowing.cpp` registers `temporary_roots` / `temporary_resources` and `temporary_full_expr`, accepting same-full-expression borrows (`mk().s.view() == "x"`) while rejecting retained escapes (`let v = mk().s.view();` -> `E0204`) and ensuring exactly-once destruction (`test_l_own4b_p06_rvalue_field_place_pending`).

- **L-DX.1 (D2.4, LD-025 — Checked `&mut T -> &T` Shared Reborrow Coercion)**:
  - `src/checker.cpp` (`Checker::coerce`): generalized the `SliceMut<T> -> Slice<T>` branch to accept any `&mut T` where a known, non-generic `&T` (`*e->type.element == *target.element && !target.interface_reference()`) is expected (call arguments, annotated `let`, struct/enum initializers, and `return`), lowering it to `Borrow("&", Dereference(e))`.
  - Bare generic type inference (`Checker::unify`) does **not** coerce `T`: `id(&mut x)` continues to infer `T = &mut Boxed`, while mixed `&mut X` / `&X` against a single `T` rejects (`E0102`), and writes through the exclusive reference while the coerced shared loan is live continue to fail with `E0202`.
  - Updated `docs/Crux_Language_Spec.md` (§6) and `tests/test_scenarios.py` / `tests/ergonomics/scenarios/s26_arenas/main.agni` (all three `s26_arenas` `L-DX.1` variants now pass).

- **L-DX.8 (D2.9 — Receiver-Driven Method Lookup)**:
  - `src/checker.cpp` (`Checker::find_method`):
    - Struct interface conformance methods defined in the receiver type's defining module (`home->name == named->module_name || home->name == structure->second->module_name`) resolve without requiring callers to explicitly import the defining module; generic instances also consult `named->interface_methods` when their instance `interface_methods` pointer is unset.
    - Enum lookups check both `enum_method` and `impl_method`, rejecting inherent-vs-conformance method collisions explicitly with `E0416`.
  - Scoped to `src/checker.cpp` per lane `#247` (`std::string::view` split in `stdlib/std/` and `modules.cpp` deferred per `#259` until after Lane 2's `L5.1a` merge).

- **HD-008 (`lsp-0`)**:
  - Updated `tests/test_lsp.py:1433` (`pub struct Point impl Copy`) for LC6 explicit `Copy` compliance.
