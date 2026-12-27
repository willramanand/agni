# L10.10 — Async Ergonomics and Lending Callables

> Status — implemented. Reviewed at `8b2be8fcf`.

Part 1 (parser, AST, codec, formatter `fmt-cx`, lowering prep) and Part 2 (`src/checker.cpp`, `stdlib/std/task`) are both implemented and verified (`l10-10-parser` and `l10-10-async-ergonomics` CTests).

This note sets the concrete design for L10.10 per [D6.9](language-simplification-design.md#d6-async-and-concurrency), [async.md](async.md#25-not-yets-item-5), [LD-030](language-decision-ledger.md), and [LD-037](language-decision-ledger.md).

## 1. Lending `Fn` / `FnMut` Prototype (LD-037)

- **Mechanism.** Existing `Fn(A): R` / `FnMut(A): R` / `FnOnce(A): R` signatures carry return-borrow provenance (`from self` or closure capture provenance in `Function::borrow_source`) tying a returned borrow or returned operation frame directly to the callable borrow.
- **No overlapping mutable calls.** Calling an `&mut` lending closure produces a value borrowing `$env` mutably (`&mut Env`); attempting a second call while that return/operation remains live triggers `E0202` (overlapping mutable loan).
- **Sequential reuse after loan ends.** Once the returned borrow or operation is dropped or awaited to completion, the `&mut Env` loan ends and the next sequential call is accepted.
- **Separate `AsyncFn*` bounds deferred.** Per LD-037, Part 2 prototypes lending `Fn` / `FnMut` plus `H.m.Op` / `task::Operation` bounds first; dedicated `AsyncFn` / `AsyncFnMut` / `AsyncFnOnce` interfaces are reconsidered only on concrete evidence of insufficient expressiveness.

## 2. Static Interface Async Ops (`H.m.Op` and `task::erased::ErasedOp`)

- **Surface syntax.** Interface requirements admit `async fn m(self: &Self, ...): R;` (and `unsafe async fn` / `async unsafe fn`, with optional default `{ ... }` bodies), setting `Function::async_function = true` on `Interface::requirements`.
- **Static dispatch.** Generic callers (`fn drive<H: Handler>(h: &H): H.handle.Op`) resolve `H.m.Op` (and `Self.m.Op` inside the interface) to the implementing type's monomorphized operation struct (`task::Operation` with `Output = R`), with zero allocation or vtable indirection.
- **Dynamic erasure via caller storage.** Calling an `async fn` through `&I` remains `E0421` (not object-safe). Callers needing dynamic dispatch erase concrete operations explicitly via `std::task::erased` (`OpVtable<T>`, `ErasedOp<T>`, `ErasedOp.in_buffer`, `ErasedOp.using`), placing frames in caller slabs, arenas, or heap storage.

## 3. Async Closures

- **Agni syntax (D1139).** Uses `async fn [move captures](params): R { body }`, arrow expression `async fn(params): R => expr` (inferring result per LD-032), and boxed `new async fn [move captures](params): R { body }`.
- **Rejected alternatives.** Rust `|x|` / `async |x|` closure syntax remains `E0003`; `-> R` return syntax remains `E0003`.
- **AST and lowering shape.** Parsed as `Function` with `closure = true` and `async_function = true` (persisted via `ast_codec.cpp` bits 32 and 40). Captures lift into `$env` (parameter 0) and feed into `lower_async_constructor` and `lower_async_poll`, storing `$env` in `op.async_slots`.

## 4. Explicit Recursive Async (`task::boxed`)

- Direct or mutual unboxed recursion in `async fn` remains `E0901` because operation frames are inline values of statically known size.
- Recursive calls break the cycle with `await task::erased::boxed(recurse(...))` (`BoxedOp<T>` alias over `AllocRef.heap()`), keeping heap allocation explicit by name.

## 5. `async fn main` Entry Point (D1142)

- **Signature.** `async fn main(): void` or `async fn main(): <integer>` (optionally `fails E`, matching synchronous `main` exit-status rules).
- **Lowering hook (`src/lowering/abi.cpp`, `src/lowering/async.cpp`).** `lower_async_constructor` / `lower_async_poll` lower `main` as a 0-parameter frame `main$op`. `Backend::emit_entry_point` avoids passing the `$op` constructor directly to `ModuleBuilder::entry_point`, routing instead to either a checker-synthesized `$async_main` wrapper or a `$async.main` trampoline invoking the `@runtime::hook("async_main")` runner (`task::rt::main_entry` driving `OsReactor` + `LocalExecutor` + signal cancellation).

## 6. Generators Boundary (LD-030)

- `gen fn`, `async gen fn` declarations, interface `async gen fn`, and `async gen fn` closures stay gated (`E0901` for `async gen`) pending shared frame/cleanup comparison in `async_transform.cpp`.

## 7. Part 1 Scope Boundary

| Component | Part 1 State | Part 2 Follow-up |
|---|---|---|
| `src/parser.cpp`, `tools/fmt-cx/layout.agni` | Accepts `H.m.Op` / `Self.m.Op`; parses & formats interface `async fn` + `async fn` closures in layout/AST mode while retaining `E0901` in semantic check | Lift `parser.cpp` `E0901` gates once `checker.cpp` resolves async interface impls, closures, and `async fn main` |
| `src/crux.hpp`, `src/ast_codec.cpp` | `Function::is_async_closure()`, `Interface::has_async_requirement()`, roundtrip codec coverage | Add `Op` projection AST/checker links |
| `src/lowering/abi.cpp`, `src/lowering/async.cpp` | `$async_main` / `@runtime::hook("async_main")` entry trampoline prep | Add `task::rt::main_entry` hook in `stdlib/std/task/` |
