# L7.4 `&mut FnOnce(A): R [+ Transfer]` & L7.7 Lazy `defer`

> Status — implemented. Reviewed at `8852dc75e`.

Design note for `L7.4` and `L7.7` (per `language-simplification-design.md` D4.2–D4.3).

## 1. L7.4 `&mut FnOnce(A): R [+ Transfer]`

### Problem
Callables invoked at most once through a borrowed handle previously required `own FnOnce` heap allocation (`Box`) or unsafe erasure (`erase_borrowed_once` in `stdlib/std/os/windows/service.agni`). `&mut FnOnce(A): R [+ Transfer]` lets callers pass stack-allocated closures or owned callables by `&mut` without heap allocation, while guaranteeing single call + leak-free cleanup.

### Semantics & Ownership
- **Type & Capabilities**: Callable interfaces accept optional `+ Transfer` (`Fn(A): R + Transfer`, `FnMut(A): R + Transfer`, `FnOnce(A): R + Transfer`). `&mut Fn*(A): R + Transfer` satisfies `MarkerKind::Transfer` in both `capability_graph.cpp` (`CapLeafRule::MutRef`) and `checker.cpp` (`marker_rule`), allowing cross-thread passing into scoped threads (`thread::Scope.start`). `+ Transfer` erases cleanly (`coerce`) to non-`Transfer` of the same kind/signature. `&FnOnce(..)` remains `E0901`.
- **Coercion & Single-Call Enforcement**:
  - Coercing `&mut f` (concrete closure or `own Fn`/`FnMut`/`FnOnce`) to `&mut FnOnce(A): R [+ Transfer]` verifies `exclusive`, signature equality, and `+ Transfer` captures when required (`fn_interface_coercion`).
  - `borrowing.cpp` treats creating `&mut FnOnce` from `&mut f` (`Expr::Cast`) as moving `f`'s call right (`Local::Moved` on `f`) while forwarding `f`'s carried loans onto the resulting fat reference so borrowed captures remain protected until the reference is consumed or dropped.
  - Calling (`cb(args...)`, wrapped in `Expr::Move` in `checker.cpp`) or forwarding (`helper(cb)`, moved instead of reborrowed in `borrowing.cpp`) consumes the `&mut FnOnce` statically. A second call, conditional move + reuse, or caller reuse of `f` fails with `E0201`/`E0203`.
- **ABI & Drop Flag**:
  - Coercion stack-allocates a 2-pointer wrapper `{ env_or_box_ptr, drop_flag_ptr }` (`crux_vt$refonce`), storing `LocalResource::flag` (or `null` if no cleanup is needed).
  - Vtable slot 0 (`crux_refoncethunk$*` / `crux_refonce_own*`) loads `{ data_ptr, flag_ptr }`, clears `*flag_ptr = false` when non-null before invoking the closure, then drops the closure environment (`drop_at` if non-`closure_once`; `release_owned_closure` if sourced from `own Fn*`).
  - If the callee never calls `&mut FnOnce`, `*flag_ptr` stays `true`, so the caller's scope cleanup drops `f` once normally.

---

## 2. L7.7 Lazy `defer stmt;` / `defer { ... }`

### Problem
Eager `defer call();` evaluated arguments and locked loans from registration until scope exit, rejecting common patterns such as `defer b.flush(); b.push(4);` (`E0202`, A2 X6) and restricting `defer` to a single non-fallible call.

### Semantics & Pipeline
- **Parser (`parser.cpp`)**: `defer` parses any single statement (`defer stmt;`) or block (`defer { ... }`) into `Stmt::body`.
- **Checker (`checker.cpp`)**: Checks `st.body` under `defer_depth > 0` and `defer_loop_floor = loop_breaks.size()`:
  - `return` (`E0106`), `break`/`continue` targeting an enclosing loop outside `defer` (`E0106`), and `try` out of `defer` (`E0303`) are rejected; loops/closures nested *inside* `defer` use their own frames cleanly (`ClosureScope` swaps `defer_depth`/`defer_loop_floor`).
  - `Result` expressions inside `defer` follow normal checking (`E0301` if unhandled; `defer discard f();` or `match` accepted).
  - `async_transform.cpp` keeps rejecting `await` inside `defer` (`E0901`).
- **Borrow CFG & Checking (`borrow_cfg.hpp`, `borrow_cfg.cpp`, `borrowing.cpp`)**:
  - `Stmt::Defer` performs no evaluation and retains no loans at registration.
  - Both `LivenessBuilder` and `ForwardBuilder` track interleaved declaration segments and `defer` entries per scope level (`close_to`, block end, `break`, `continue`, `return`, `Expr::Try` liveness).
  - On exit from each scope segment, declarations registered *after* a `defer` close first (`Step::Close`), then the `defer` body runs, then earlier declarations close — matching runtime reverse-registration cleanup.
  - `Stmt::Return` with active `defer`s splits into `Step::ReturnEval` (evaluates & verifies return value, holding returned loans across cleanup via `state.defer({&st, -1, {value}})`) -> `close_to(-1)` -> `Step::ReturnFinish` (runs `check_results`).
- **Lowering (`lowering/statements.cpp`)**:
  - `Stmt::Defer` allocates and arms only its `.live` boolean flag.
  - `cleanup_deferred` branches on `.live`, clears `.live`, swaps `owned_temporaries` around `statement(*st.body)` so statement slots stay isolated across multiple exit paths, and indexes `scopes` safely across nested pushes.
