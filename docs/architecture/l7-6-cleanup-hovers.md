# Phase 4: L7.6 Cleanup Matrix Traces & LSP Ownership Hovers

> Status — implemented. Reviewed at `f60fae474`.

## Design §8 Unified Cleanup Matrix Verification

- Tests in `tests/test_l7_6_cleanup_and_hovers.py` cover the Design §8 cells across probes `p10`–`p16` (`lang-review/02-callables-errors-cleanup.md`):
  - **Synchronous owned values & `defer` (`p10`, `p11`)**: fallthrough, early `return`, `try`-error propagation, `break` / `continue` loop exits, reverse declaration/registration order (`drop 2, defer 1, drop 1`), move transfer duty, assignment overwrite order, and explicit `discard move x`.
  - **Partial moves & partial construction (`p10`, `p13`)**: moving one owned field leaves remaining fields dropped on every exit; a `try` failure midway through struct literal initialization drops already-initialized fields without dropping uninitialized ones.
  - **Linear obligations (`p11`, `p12`)**: unconsumed `linear` rejection (`E0208`) on fallthrough / success `return` / `break` / `continue` / `return sub()`, vs rollback destructor running on `try`-error, literal `return err(...)`, and `async fn` cancellation (`p11`, `check_frame_cancellation`).
  - **Panic termination & threads (`p13`, `p14`)**: panic aborts with non-zero exit without running destructors or `defer`; joined threads drop moved closure captures cleanly, while detached threads never run cleanup on main process exit.
  - **Callable cleanup & `Uninit<T>`/`forget` (`p15`)**: uncalled `own FnOnce` and `&mut FnOnce` closures drop owned captures once on scope exit; `Uninit<T>` and `memory::forget` skip `drop fn` (and `forget` rejects linear `E0102`); `defer` retains its loans until block end (`E0202`, `p16`).
  - **Async cells (`async_op`, Phase 6 follow-ups resolved in `f4c536ac0`)**: synchronous cancellation drop of live frame slots, `async fn` linear-without-destructor rejection (`E0208`), `defer await`, and `@task::not_across_await` (`E0923`) cells are all verified in `tests/test_l7_6_cleanup_and_hovers.py`.

## Manual Teaching Tables

- `docs/manual/07-cleanup.md`: Exit and cleanup behavior matrix matching Design §8 + documented exceptions.
- `docs/manual/18-closures.md`: Callback decision table (`#choosing-a-callback-form`) comparing `fn`, generic `Fn`/`FnMut`/`FnOnce`, `&Fn`/`&mut FnMut`, `own Fn*`, and `Transfer`/scoped forms.

## LSP Ownership Hovers (`src/lsp/features_navigation.cpp`)

- `ownership_hover_notes` attaches concise ownership lines to `textDocument/hover` responses:
  - **Receiver view**: `exported_receiver_view` (when `systems_block` did not emit `inferred_receiver_view`).
  - **Borrow origin**: `Borrow origin: from <param[.field]>` or `static read-only` on borrow-returning functions/methods.
  - **Capabilities & failing path**: `Caps: Copy=..., Transfer=..., Share=..., Plain=...` (+ `Linear`/`Drop`/`Borrows`) with recursive first failing part (`!Copy`, `!Transfer`, `!Share`) on structs, enums, fields, constants, and locals.
  - **Closure captures**: `Closure captures: name (mode)` from `Function::closure_captures` on closure values and locals.
  - **Live-across-await**: `Live across await (<N> await points): ...` on `async fn` and `Across await: ...` on locals inside `async fn`.
  - **Allocation marker**: `Allocation: returns heap-allocated own ...` / `owns heap own ...` / private `alloc=...` alongside existing `new` allocation & `L5.4` `Contract:` cards.
