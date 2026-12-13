# Phase 5 — LD-039: Borrowed Errors Deferral Evidence & Escape Boundaries

> Status — accepted. Reviewed at `8ad16bb7c`.

## Decision Summary (D4.4, LD-039)

Borrowed error payloads (for example `ref struct` / `ref enum` errors returned via `T fails E`) remain deferred as a general error-handling idiom until provenance and non-escape guarantees are established uniformly across all four propagation/lifetime boundaries below. Current compiler checks in `src/checker.cpp`, `src/borrowing.cpp`, and `src/async_transform.cpp` enforce strict storage and non-escape rejections on every tested escape path (`tests/test_ld039_borrowed_errors.py`).

## Verified Boundaries Across the Four Paths

| Path | Provenance & Storage Requirement | Verified Compiler Rejection |
|---|---|---|
| **(a) `try` propagation** | A returned `Result<T, E>` borrowing from inputs must tie its origin with `from ...` (`from s` defaults for a single borrowed input); returning a borrow of a local owner or mismatched input fails. Holding a borrowed `Result` across mutation also conflicts. | `E0204` (`borrow_nonstatic_result` / `borrow_return_input`), `E0212` (`ambiguous_function` for ≥2 inputs without `from`), `E0202` on conflicting mutation (`src/borrowing.cpp`). |
| **(b) `wraps` error wrapping** | `wraps` requires a nominal error type (`src/checker.cpp` `check_wrap_target`); plain `enum` error types cannot store `&T`, `ref struct`, or `ref enum` payloads (`storage_ref_payload` / `storage_borrowed_payload`). `ref enum` wrappers enforce the same `from` provenance across both explicit `try` and implicit `return r;`. | `E0207` on plain `enum` wrapping `ref struct` / `ref enum`, `E0305` on wrapping a raw/borrowed reference type (`&T`), `E0204` on `ref enum` `wraps` escaping a local owner via `try` or return. |
| **(c) Temporary owners** | A borrowed error payload cannot outlive a temporary owner created in a `return err(...)` expression, `if` / `try` branch, or an unpinned call initializer (`&String.from(...)`). | `E0204` on temporary-backed `return err(...)` and `try` escapes; `E0902` (`temporary_loan`) when retaining a loan into an unbound owning temporary. |
| **(d) `async` suspension points** | `async fn` cannot return borrowed values/errors (`async_fn` borrow-return deferral), and `async_transform` rejects frame-local loans (`frame_loan`) or unpromised `!Transfer`/`!Share` borrows held across `await` (including awaited child operations). | `E0901` (`an async fn returning a borrow is not implemented yet`), `E0209` on frame-local borrowed `Result` / child `Operation` across `await`, `E0865` on non-`Transfer`/`!Share` borrowed error across `await`. |

## Evidence & Positive Controls (`tests/test_ld039_borrowed_errors.py`)

- Negative suite tests all four boundary classes: local/`try`/mismatched-`from`/conflicting-mutation propagation, plain & `ref enum` `wraps` payloads (`try` and implicit wrap-return), temporary owners, and `async fn` return + across-`await` suspension.
- Positive control confirms owned error wrapping (`wraps` in synchronous `fn` and `async fn`) and strictly in-scope `ref struct` error handling (`from s`, never escaping `s`).
- Why still deferred: ergonomic multi-layer wrapping (`wraps` with owned outer enums) and returning borrowed errors across `async fn` suspension points remain unsupported (`E0207`, `E0901`, `E0209`), matching [LD-039](language-decision-ledger.md) and [design §D4.4](language-simplification-design.md#d44-errors-l75).
