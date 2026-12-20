# Reborrows through mutable fields and full-expression temporaries

> Status — implemented. Reviewed at `45f09e703`.
> L-OWN.3 (`d3f1f40b8`), L-OWN.4a (`d3f1f40b8`), and L-OWN.4b (`ebc7f3fe7`) implemented.

## Problem

1. **L-OWN.3 (`ownership/p05`).** Passing a `&mut` field reached through a `&mut`
   reference (`self.conn.bump()`, `Conn.bump(self.conn)`, `s.conn.bump()`) failed
   with E0902 (`borrow.reference-liveness`) on the last use of the root binding.
   In `src/borrowing.cpp`, the `reborrow_root` `through_deref` path evaluated
   `expression(*arg, state, true)` (pruning `self` when dead after `*arg`) and
   then re-walked `places(*arg, state)` after `self` had been pruned. Callers had
   to write explicit `&mut *self.field` workarounds in `stdlib/std/` and packages.
2. **L-OWN.4a (`ownership/p06` `t1`/`t12`).** Equality and similar operations on
   borrowed temporary results (`temp().view() == "x"`, `let b = temp().view() == "x";`)
   materialize `Expr::Temporary` slots for the operands (`&(temp().view())`),
   and `store_scan` rejected any loan rooted in `temporary_resources` or
   `temporary_roots` even when the destination was a later `Expr::Temporary` in
   the same full expression.
3. **L-OWN.4b (`ownership/p06` `t14`).** Field access on an rvalue (`mk().s.view()`)
   still fails with E0902 (`borrow.temporary-field`) because `src/checker.cpp`
   wraps `mk().s` in `Expr::Temporary(mk().s)` rather than materializing the base
   `mk()` into `Expr::Temporary` and marking `mk().s` as `is_place = true`.
   Accepting `mk().s` in `src/borrowing.cpp` without that `src/checker.cpp`
   change would cause `src/lowering/expressions.cpp` to construct an unconsumed
   `owned_temporary(mk())` alongside the `Expr::Temporary` copy and double-free
   `mk().s`.

## Approach

### L-OWN.3: Canonical `&mut *place` reborrow in `src/borrowing.cpp`

- Extract `deref_places()` from `place_paths(Expr::Dereference)` and
  `borrow_places()` from `Expr::Borrow`.
- In `Expr::Call`, when `reborrow_root && through_deref` holds, canonicalize the
  implicit `&mut` place argument to `&mut *arg` directly: evaluate `deref_places`
  once on `*arg`, keep `arg.get()` as the `identities` / `receiver_contract` /
  `deferred_receiver` site and `arg->span` as the span, and route method
  receivers (`argument_index == 0`) through two-phase reservation and
  `arg0_view` when applicable.
- Remove redundant `&mut *self.<field>` call-argument workarounds in `stdlib/std/`
  (`array_list.agni`, `deque.agni`, `hash_map.agni`, `ordered_map.agni`, `async_tcp.agni`,
  `sql/conn.agni`). Package workarounds (such as `weft`) remain queued for the
  package migration phase, and the four files owned concurrently by LC4a
  (`mysql/conn.agni`, `http/message.agni`, `http/h2.agni`, `websocket/transport.agni`)
  are untouched.

### L-OWN.4a: Same-full-expression temporaries in `store_scan`

- Track active full-expression IDs via `FullExprScope` across statement steps,
  loop/branch conditions, return expressions, match guards, and match arms
  (pushing an inner scope per match arm so arm-local temporaries drop at arm end
  before outer post-match temporaries).
- Record each `Expr::Temporary` root's enclosing full-expression ID in
  `temporary_full_expr`.
- In `store()` / `store_scan()`, allow `temporary_resources` and
  `temporary_roots` loans only when `temp_store` is true (`Expr::Temporary`)
  and `active_temporary_root(path.root)` holds; keep `E0902 borrow.temporary-loan`
  for named locals (`let v = temp().view();`), assignments, and arm-local
  temporaries escaping into outer expressions.

### L-OWN.4b: Pending `src/checker.cpp` work

- Deferred until `src/checker.cpp` is available: materialize the rvalue base of
  an `Expr::Member` chain into `Expr::Temporary` and mark the field `is_place`
  for receiver / `&` borrows so `mk().s.view()` compiles without copying `mk().s`
  out of an unconsumed `mk()` temporary.

## File Map

- [src/borrowing.cpp](https://github.com/willramanand/agni/blob/45f09e703ab66f3555cd1e668fa692583d11339d/src/borrowing.cpp) — `deref_places`, `borrow_places`,
  `through_deref` canonicalization, `FullExprScope`, `active_temporary_root`,
  `store` / `store_scan`
- [stdlib/std/collection/array_list.agni](../../stdlib/std/collection/array_list.agni)
- [stdlib/std/collection/deque.agni](../../stdlib/std/collection/deque.agni)
- [stdlib/std/collection/hash_map.agni](../../stdlib/std/collection/hash_map.agni)
- [stdlib/std/collection/ordered_map.agni](../../stdlib/std/collection/ordered_map.agni)
- [stdlib/std/net/async_tcp.agni](../../stdlib/std/net/async_tcp.agni)
- [stdlib/std/sql/conn.agni](../../stdlib/std/sql/conn.agni)
- [tests/test_compiler.py](../../tests/test_compiler.py) — L-OWN.3 `p05`,
  L-OWN.4a `p06` (`t1`, `t12`, named-local `E0902`), temporary `dropck` tests,
  and skipped pending test for L-OWN.4b (`t14`)

## Verification

- `test_compiler.py`: `test_l_own3_p05_mut_field_reborrow`,
  `test_l_own4a_p06_same_full_expr_temporaries`,
  `test_l_own4a_temporary_dropck` (dense, sparse crosscheck, and native runtime
  drop order), plus skipped `test_l_own4b_p06_rvalue_field_place_pending`.
- `ctest`: `borrow-regions`, `borrow-harness`, `borrow-model`, `borrow-diff`,
  `doc-examples-std`.
