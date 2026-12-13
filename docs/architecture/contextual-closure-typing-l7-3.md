# L7.3 — Contextual Closure Typing

> Status — implemented. Reviewed at `d778d1f58`.

## Summary (D4.1, LD-019, LD-032)

L7.3 extends closure literals (`fn(x) => expr` and `fn(x) { ... }`) to fill omitted parameter types and return types from their immediate contextual signature without changing capture semantics, allocation policy (`N3`/`N4`), or signature explicitness on named functions (`Fn` / `FnMut` / `FnOnce`). It also adds anonymous callable bound sugar (`f: FnMut(A): R`) for function parameters.

## Rules Implemented

1. **Parser (`src/parser.cpp`)**:
   - Closure parameters (`f.closure == true`) may omit `: Type` (`fn(x) => x + 1`, `fn(x, y) { return x + y; }`). Non-closure functions still require explicit parameter types.
   - `{ ... }` block closures omitting `: R` record an omitted result type so concrete immediate context fills `R` (falling back to `void` when uncontextualized; explicit `: void` is preserved). `=>` closures keep `infer_closure_result = true`.
   - Non-closure function parameters with bare `Fn(A): R`, `FnMut(A): R`, or `FnOnce(A): R` types desugar into synthetic trailing callable generic bounds (`$Fn<k>: Fn..`) so explicit call type arguments only count user-written generic parameters.

2. **Contextual Inference (`src/checker.cpp`)**:
   - Immediate contexts supplying closure parameter and return types:
     - Generic callable bounds `F: Fn(A): R`, `FnMut`, `FnOnce` (and `&F`, `&mut F`, `own Fn..`, bare `f: FnMut(..)`)
     - Borrowed dynamic closure views (`&Fn(A): R`, `&mut FnMut(A): R` via `Expr::Borrow`)
     - Owned boxed closures (`own Fn(A): R` via `new fn [move ...]` in `boxed_closure`)
     - Native function pointers (`fn(A): R`)
     - Struct field initializers (`Expr::Initializer`)
     - Typed `let` / `var` bindings (`Stmt::Binding`) and assignments (`Stmt::Assign`)
     - Function `return` expressions (`Stmt::Return`)
   - **2-pass generic argument deferral (`generic_call`)**: When calling generic APIs like `Iter.map` or `Result.map_err`, non-closure arguments (and receiver types) bind input parameters (`Item`, `E`) on pass 1. Pass 2 supplies those concrete parameter types to the closure literal while leaving generic output `U` / `E2` open; checking the `=>` body computes `U` / `E2`, which `fn_argument_signature` unifies back into the generic call.
   - **Enclosing generic propagation**: If a filled parameter or contextual return type mentions an enclosing function's type parameter, the lifted `$closure` function inherits those enclosing generics cleanly.

3. **LD-032 Strict Non-Backtracking & B3 Void Rejection**:
   - Without an immediate callable context, closures require locally typed parameters and infer only an `=>` expression's return type.
   - Missing parameter types without immediate context fail immediately at the parameter with `E0102`; the checker never consults later calls to infer closure parameters.
   - An `=>` closure producing a non-void value in a `: void` (like `fn()`) context still rejects silent `void` coercion (B3).

## Deferred Follow-Ups

- Quiet-host `<= 1%` Vortex edit benchmark measurement and optional stdlib closure-annotation sweep (`>= 80%` literal reduction) are tracked for Hardening Phase.
