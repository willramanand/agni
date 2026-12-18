# L10.4 Design Note & Proof Sketch: Flow-Based Pinning (D1127 + P1–P5)

> Status — implemented. Reviewed at `d2d054169`.

Tracks: [language-simplification-roadmap.md](language-simplification-roadmap.md) (`L10.4`), [language-simplification-design.md](language-simplification-design.md) (`D6.3`), [04-async-concurrency.md](lang-review/04-async-concurrency.md) (`§C3` 20-row audit), [async.md](async.md) (`§2.1`).

---

## 1. Problem

Async operations may hold internal self-borrows across suspension points once `E0209` is lifted for `async fn`. Today, suspended `Operation` values move freely between polls (D1088), so `async_transform.cpp:792` (`frame_loans`) conservatively rejects *every* frame-local borrow live across `await` with `E0209`, forcing ordinary async code (probes `p02`, `p09`, `p18`) and stdlib code (`std/sql/async_sql.agni`: 92 `AtomicShared` + 90 `.lock()` calls) into heap + atomic refcounting workarounds.

Meanwhile, `std::task::Operation.poll` documents "not moved after first poll (D1058)" (`stdlib/std/task.agni:256`), and `LocalExecutor.spawn_in` (`stdlib/std/task/local.agni:132`) is `unsafe` solely because nothing statically enforces that the spawned `Task<O>` stays unmoved until drop.

**Rejected alternatives** (per `04-async-concurrency.md §C3` and `LD-023`):
- **Rust `Pin<P>` + `Unpin`**: wrapper noise, pin-projection boilerplate across all APIs.
- **Heap frames** (Swift/Kotlin/.NET): violates zero-hidden-allocation design rule (N11a).
- **Address stamp check only**: converts compile-time memory errors into runtime panics (`P0012` / leaks); kept only as an optional debug assert inside unsafe raw-pointer executors.
- **Self-relative frame offsets**: unsound when references escape frames into synchronous callees or `ref struct` values.

**Chosen design:** Flow-based pinning (`D1127`) hardened with soundness rules `P1–P5`, diagnostic `E0211`, structural `fixed`, the `pin` parameter modifier, `Operation.poll(pin self)`, `Task.take(pin self)`, safe `LocalExecutor.spawn_in(pin slot)`, and one shared post-check pass (`check_pinning`).

---

## 2. Language Surface: `pin` Parameter Modifier & Structural `fixed`

### 2.1 `pin` Parameter Modifier

`pin` is a parameter capability modifier in `Parameter::pinning` (parsed alongside `var` in `src/parser.cpp`), legal only on `&mut T` parameters (including `&mut Self` receivers):

```agni
fn poll(pin self: &mut Self, cx: &mut Context): Poll<Self.Output>;
pub fn LocalExecutor.spawn_in<O: task::Operation>(self: &mut Self, pin slot: &mut Task<O>): bool;
```

- **Call-site effect:** Passing `&mut place` to a `pin` parameter records a **pinning use** of `place`.
- **Callee-site effect:** Inside the callee body, a `pin` parameter's `&mut` binding starts with the **pin-ref** flow fact when the pointee type is `Fixed` or `maybe-Fixed`. Any `@task::fixed` container such as `Task<O>` is unconditionally `Fixed` regardless of `O`, so `Task<Sleep>` gets full pin enforcement inside `spawn_in` and `poll`.
- **Receiver capability inheritance (`Operation.poll`):** Per `Crux_Language_Spec.md` receiver capability matching, conformance implementations inherit `pin self` from the interface method whether or not the `impl` spells `pin` explicitly (avoiding churn across ~45 hand-written stdlib leaves while enforcing pin-ref rules inside every implementation body). Mismatched `pin` on non-`pin` interface methods is rejected, and non-`&mut` parameters with `pin` are a parse/check error (`E000x` / `E0211`).
- **Format & snapshot serialization:** Formatter emits `pin` before parameter name; AST/module snapshots (`src/ast_codec.cpp:55,120`) pack `TypeTraits::fixed` and `Parameter::pinning`.

### 2.2 Structural `fixed` (`TypeTraits::fixed`)

A type is `Fixed` (carries `TypeTraits::fixed`) if:
1. It is a compiler-synthesized `async fn` operation frame (`<f>$op`), or
2. It is an executor/slot/leaf struct explicitly annotated `@task::fixed` (e.g., `Task<O: Operation>` whose address is linked into `LocalExecutor`, or OS-address-pinned leaf handles whose `drop` cancels and waits), or
3. **Structurally**, it is a `struct`, `enum`, tuple, or fixed array `T[N]` holding at least one `Fixed` type by value.

**Cut points (stop structural propagation):**
- `own T`: NOT `Fixed` even if `T` is `Fixed`. Moving an `own T` box moves the box pointer on the stack without relocating `*b` in heap storage (`Rule P2` protects `*b` independently).
- `Shared<T>`, raw pointers `T*` / `const T*`, `&T` / `&mut T`, and function pointers: NOT `Fixed`.
- `gen fn` iterators: NOT `Fixed` (`D1128` keeps `E0209` for generators so iterators move freely).
- Hand-written operations without `@task::fixed` (e.g. `Sleep`): NOT `Fixed` unless containing a `Fixed` field, so trivial leaf ops keep moving freely when unpinned. Meanwhile, wrapping a non-`Fixed` leaf in `Task<Sleep>` (`@task::fixed`) makes the slot `Fixed` once constructed so `spawn_in(pin slot)` pins it cleanly.

**Generic conservatism (`maybe-Fixed`):** Inside generic bodies, any type parameter `O` bounded by `task::Operation` (or carrying an unconstrained generic type that can accept `Fixed`) counts as **`maybe-Fixed`** for conservative checking of `P1–P5` inside the generic body (separate-compilation friendly). Caller sites still check concrete `Fixed` status on `&mut` passing and moves.

---

## 3. Flow Facts & Soundness Rules P1–P5

### 3.1 Tracked Facts (per function, flow-sensitive)

Each function analysis tracks two flow maps per CFG block:
1. `pinned_places`: set of tracked place paths `p` (base local/by-value param + structural projection chain, queried with prefix/extension overlap matching `moved_at` in `src/borrowing.cpp:957`).
   - **Generated by a pinning use** of `p`:
     - `await p` (when polling a named local/place op directly)
     - `p.poll(cx)` or any call passing `&mut p` to a `pin` parameter
     - Direct call to any `pin self` method (`slot.take()`)
   - **Propagated across CFG:** At branch merge (join point), `pinned_places` takes the **union** (must-not-move if *maybe*-pinned on any incoming edge).
   - **Cleared ONLY when:**
     - `p` (or a strict prefix of `p`) is overwritten in place (`p = expr;` — semantics guarantee `drop_in_place(old_p)` executes *before* `expr` constructs at `addr(p)`), OR
     - `p` goes out of storage scope (reverse-order drop in place).
2. `pin_refs`: boolean/fact per reference binding/temporary (`let r = &mut p;` where `p` is pinned, or a `pin` parameter `slot: &mut T`, or a `from`-inherited return).
   - **Field projection from pin-ref `r`:**
     - `&mut r.f` where `field f` has `Fixed` / `maybe-Fixed` type $\implies$ result is a **pin-ref**.
     - `&mut r.f` where `field f` is NOT `Fixed` (e.g., an `i32` counter or buffer inside a wrapper struct) $\implies$ result is a **plain `&mut Field`** (safe to mutate/replace independently).
   - **`if let` / `match` bindings:** Borrowing/matching into a pinned place or pin-ref (`if let opt = &mut p.sub`) propagates pin facts onto the bound reference pattern if the matched payload type is `Fixed` / `maybe-Fixed`.

### 3.2 Rules P1–P5 (Closing D1127 Audit Gaps)

| Rule | Audit Row(s) Closed | Exact Enforcement | Violation |
| --- | --- | --- | --- |
| **Base no-move** | #1, #2, #3, #14, #18 | Moving `p`, a prefix of `p`, an extension of `p`, `*r` (for pin-ref `r`), calling `memory::forget(move p)`, capturing `move p` into `[move p]` closure, or passing `&mut p` / pin-ref to a **non-`pin`** `&mut T` parameter while `p` is pinned. | `E0211` |
| **P1 (Tracked places only)** | #8 | A pinning use (`await p`, `p.poll(cx)`, `&mut p` to `pin` param) is legal **only** on a **tracked place**: local / by-value param + structural projections (fields, enum payloads, whole fixed-array elements `a[i]` pinning whole array `a`) + `*b` where `b` is an `own` held in a tracked place + `*r` where `r` is a pin-ref. Pinning through indexing `vec[i].poll(cx)` (`SliceMut` / operator `&mut`), `*cell.get_mut()`, or raw ptr `*raw_ptr` (unless inside `unsafe` / pin-ref) is rejected. (Reallocating `vec.push()` then cannot move a live self-ref frame.) Note: `await foo()` on a fresh rvalue directly owned by `await` creates an anonymous compiler-tracked frame slot and is tracked. | `E0211` |
| **P2 (No move out of `own` box)** | #9 | Moving a `Fixed` / `maybe-Fixed` value **out of `*b`** (`move *b`, returning `*b`, destructuring `*b`) is **always** an error (`drop(*b)` and in-place `*b = next_val` remain legal). Moving the box handle `move b` stays free because heap storage does not relocate when `own T` moves. Closes the `pin *b; consume(move b); // callee moves *b` hole across separate compilation boundaries. | `E0211` |
| **P3 (`from` return propagation)** | #10 | If a callee signature returns `&mut R from src_1, ...` and **any** `src_k` in its `from` clause is a `pin` parameter (or at call site the argument for `src_k` is pinned / a pin-ref) AND `R` is `Fixed` or `maybe-Fixed`, the returned reference at the call site is marked as a **pin-ref**. Closes `fn Task.op_mut(pin self): &mut O from self` laundering into `memory::replace`. Immutable `&R from ...` stays safe. | inherits pin-ref (downstream move/replace $\implies E0211$) |
| **P4 (Pin-refs not storable)** | #11 | A pin-ref (`r: &mut Fixed`) may **not** be stored into a `ref struct` / `struct` field initializer, enum variant payload, closure capture (`fn [r]` / implicit capture of `&mut` pin-ref), `Context`, array literal, or passed as a generic value type argument `T = &mut Op` (e.g., `select(&mut fut_a, &mut fut_b)`). Combinators take ops by value (`join`, `select`, `Task.new`). | `E0211` |
| **P5 (No bitwise copy)** | #12 | Any type with `TypeTraits::fixed` (structural or `async fn` or `@task::fixed`) cannot implement or derive `Copy` or `Plain`, and is rejected by safe bitwise copy / transmute intrinsics. | `E04xx` / `E0211` |

**Complementary invariants scheduled cleanly across L10.4 + L10.5:**
- **Audit #13 (Frame drop order):** `lowering/async.cpp:282-292` (`drop_async_frame`) drops active state slots in reverse declaration order. L10.5 keeps slot order = declaration order (including `$await` child op slots), prohibits D1085 layout-overlap aliasing from reordering drops across self-borrowed locals and `$await` fields, and validates every async state under ASan.
- **Audit #20 (Unsafe raw-address executors):** Keep `poll_task` thunk invariant (`stdlib/std/task/local.agni:249`) guarded by optional debug-only self-address stamp (`P0008`-class assert: record `addr` on first poll, panic if `addr != &raw *slot` on subsequent poll, compiled out in release).

---

## 4. Diagnostic Code `E0211`

`E0211` is already reserved in `src/diagnostic_index.inc:46`:
`DIAGNOSTIC(E0211, "reserved for pinning violations", "")`

Keep `E0210` solely for invalid destructor result/effect (`src/diagnostic_index.inc:45`) and keep `E0209` for `gen fn` (`src/async_transform.cpp:544,862`).

**`E0211` message templates + secondary notes:**
1. Move of pinned place: `"cannot move '<place>' after it has been pinned"` + note `"pinned here"` at the first pinning use in the CFG.
2. Pin-ref passed to non-`pin` `&mut`: `"cannot pass pinned '&mut <type>' to non-pin parameter '<param>'; callee could replace or swap the value"`.
3. Non-tracked pinning use (**P1**): `"cannot pin value reached through non-tracked place (indexing, interior cell, or unpinned '&mut')"`.
4. Move out of `own` box (**P2**): `"cannot move 'fixed' value out of 'own <type>'; drop or overwrite in place instead"`.
5. Storing pin-ref (**P4**): `"cannot store a pinned reference inside a struct, enum, closure, or generic value argument"`.

---

## 5. Implementation Architecture: Single Shared Post-Check Pass

Pinning uses occur in **both** async and synchronous code (`LocalExecutor.spawn_in`, wrapper ops, combinators), so checking cannot live solely inside `async_transform.cpp`. Meanwhile, keeping two copies in `src/borrowing.cpp` (C++ frontend) and `compiler/src/borrow/flow.agni` would reintroduce borrow-checker parity drift.

**Decision:** Implement L10.4 checking as **one shared post-check pass** (`src/pinning.hpp` / `src/pinning.cpp`: `check_pinning(Program&, Source&)`), invoked cleanly from the pipeline right after `check_borrows` (and before `async_transform`):

1. **Trait computation (fixed-point over nominal types):** Mark every `$op` from `async fn`, every `@task::fixed` struct, and close structurally over structs, enums, tuples, and fixed arrays (stopping at `own T`, `&T`, `&mut T`, pointers, `Shared<T>`). Enforce **P5** (reject `Copy` / `Plain` on any `Fixed` type; enforce non-`Fixed` generic bounds where needed).
2. **Signature & conformance check:** Validate `pin` only modifies `&mut T` parameters; enforce receiver capability match across `interface` definitions and `impl` blocks (inheriting `pin self` automatically for `Operation.poll` and checking body rules); verify `from` propagation consistency (**P3**).
3. **Per-function flow-sensitive pass (`check_pinning`):**
   - Walk checked AST/statements in CFG order per function (both regular functions and async bodies/generic bodies using `maybe-Fixed` on `Operation`/unconstrained generic params).
   - Maintain `pinned_places` (`MovedField`-style `Projection` trie supporting prefix & child conflict lookup) and `pin_refs` (`LocalId -> PinSource`).
   - Check `P1` at pinning calls/awaits, `P2` at `*own_ptr` deref moves, `P3` at `from`-annotated call results, `P4` at struct/enum/closure/generic value sites, and base move / non-`pin` `&mut` handoffs.
4. **Handoff boundary with L10.5:** In L10.4, `src/async_transform.cpp:792` (`frame_loans` emitting `E0209`) remains active for `async fn` until L10.5 verifies frame slot declaration-order drops across all states and removes the `E0209` `async fn` gate (`!f.generator`). This preserves zero unsoundness window between L10.4 and L10.5.

---

## 6. `std` Library Updates & Audit

### 6.1 `Operation.poll(pin self)` (`stdlib/std/task.agni`)

- Update `Operation.poll` (`stdlib/std/task.agni:263`):
  ```agni
  fn poll(pin self: &mut Self, cx: &mut Context): Poll<Self.Output>;
  ```
- Combinators (`Join.poll`, `Join3.poll`, `Select.poll` at `stdlib/std/task.agni:728,795,872`) and ~45 hand-written leaf `Operation` implementations automatically inherit `pin self` (explicitly spelling `pin self` on `Join`/`Join3`/`Select` keeps intent crystal-clear; inner field projections `self.left.poll(cx)` / `self.first.poll(cx)` legally produce `pin` sub-places because `Join`/`Select` hold ops structurally by value).
- **Important nuance on `Select` (`stdlib/std/task.agni:694,872`):** `Select<A, B>` holds `A` and `B` **by value** (not `&mut A`/`&mut B`), so `Select` cleanly complies with **P4**. Loops calling `select(&mut a, &mut b)` remain disallowed under P4 until a future `pin` field modifier is justified.

### 6.2 Std `&mut self` Audit for `Fixed` Holders (Audit Row #19)

If a generic/container type can hold a `Fixed` value `O` by value, any `&mut self` method on it is unreachable once a `Fixed` instance is pinned unless that method either takes `pin self: &mut Self`, takes `&self`, or only runs pre-pin (constructor / unpinned move):

| Type / Function | Holds `Fixed` by value? | Current `&mut self` / `&mut` signature | Audit Decision |
| --- | --- | --- | --- |
| `task::Operation.poll` | `Self` (`O: Operation`) | `fn poll(self: &mut Self, cx: &mut Context)` | **Change to `pin self: &mut Self`** (`task.agni:263`). |
| `task::Join/Join3/Select.poll` | `A, B, (C): Operation` | `fn poll(self: &mut Self, ...)` | **Inherits / spells `pin self: &mut Self`** (`task.agni:728,795,872`). |
| `task::local::Task<O>` (`op: O`, `output: O.Output?`) | Yes (`op: O` by value) | `Task.is_spawned(&self)`, `Task.operation(&self): &O from self`, `Task.take(self: &mut Self): O.Output?` | **Change `Task.take` to `pin self: &mut Self`** (`local.agni:77`); body only calls `memory::replace(&mut self.output, null)` and never touches/relocates `self.op`, so safe on a pinned `Task<O>`. `is_spawned` & `operation` stay `&self`. |
| `memory::replace`, `memory::swap` | Generic `T` | `(dst: &mut T, val: T)` / `(a: &mut T, b: &mut T)` | **Keep non-`pin`** (mandatory! Passing a pinned `Task`/`async fn` op MUST fail with `E0211`). |
| `ArrayList<T>`, `Deque<T>`, `HashMap<K, V>` | Generic element (if admitted by generics) | `push`, `pop`, `get_mut` / `[]` (`&mut T` indexing) | **Keep non-`pin`**: containers may reallocate, so `list[i].poll(cx)` is blocked by **P1** (untracked `&mut` return from `index_mut`). Dynamic collections of pinned ops use dedicated pinned arenas / `task::Group`. |
| `Cell<T>`, `RefCell<T>`, `Mutex<T>`, `RwLock<T>` | Inner `T` | `get_mut(&mut self)`, `lock(&mut self)` | **Keep non-`pin`**: raw interior mutability / guards do not track pin state across guard release; pinning through `*cell.get_mut()` is rejected by **P1**. |
| `Option<T>.take`, `Result` helpers | Inner `T` (if `Fixed`) | `take(self: &mut Self)` | **Keep non-`pin`** on `Option<T>` (`Option.take` moves `T` out, which would break pin!). Structural `if let inner = &mut opt_place` on the owning enum place uses pattern projection instead. |

*Tooling aid (Audit #19):* Add a small verification query in `check_pinning` (under `--explain` or unit test hook) listing every `&mut self` method on structs containing `Operation`-bounded or `@task::fixed` fields without `pin self`, ensuring future stdlib additions are audited automatically.

### 6.3 Making `LocalExecutor.spawn_in` Safe (`stdlib/std/task/local.agni`)

Currently `stdlib/std/task/local.agni:132` is `pub unsafe fn LocalExecutor.spawn_in<O: task::Operation>(self: &mut Self, slot: &mut Task<O>): bool` for two reasons (`local.agni:130`):
1. `slot` (`Task<O>`) must not move while linked to the executor (until finished or dropped).
2. `self` (`LocalExecutor`) must not move while spawned tasks exist because `slot.link.owner` and `Waker` store `&raw *self` / `&raw *entry`.

**Eliminating `unsafe` cleanly in L10.4:**
1. **`Task<O>` `@task::fixed` + `slot` safety via `pin slot`:** Marking `Task<O>` `@task::fixed` ensures *every* `Task<O>` (including non-`Fixed` leaves like `Task<Sleep>`) is `Fixed` and tracked under pinning rules, closing UAF if a `Task<Sleep>` moves after `spawn_in`. Changing parameter `slot: &mut Task<O>` to **`pin slot: &mut Task<O>`** triggers caller pinning (`pinned(slot)` until `slot` is overwritten or dropped). Either overwrite or scope exit runs `drop fn Task` **in place** (`local.agni:81`), which clears the executor entry via `release_entry` before `slot`'s address is ever reused or freed.
2. **`LocalExecutor` movability (`async.md:81`):** Allocate the executor's `Entry` array & metadata behind a single heap-owned header (`TableBox` / `own` backing struct allocated once in `LocalExecutor.using`) and store that **table header address** in `Link.owner` instead of `&raw *self` (`LocalExecutor`). Moving the `LocalExecutor` wrapper handle on the caller's stack then leaves `entries` and `Link.owner` invariant, so `LocalExecutor.spawn_in` has **no caller address contract on `self`** and becomes completely **safe** (`pub fn LocalExecutor.spawn_in<O: task::Operation>(self: &mut Self, pin slot: &mut Task<O>): bool`). Remove `unsafe` at the ~8 manual/test/fixture call sites listed in `async.md:94-96`.

---

## 7. Written Soundness Proof Sketch

**Goal (Memory Safety Invariant $\mathcal{I}$):** Whenever a self-borrow reference $r$ pointing into an async operation frame (or `@task::fixed` object) $F$ stored at memory address $A$ is created during `poll`, $F$ remains resident at exact address $A$, undisposed and unduplicated, until after all self-references into $F$ cease to be live (specifically, until $F$ is dropped in place).

**Proof Sketch (by Induction over Dynamic Execution Steps & Static Program Rules):**

1. **Base (Construction / State 0):** Calling `async fn f(...)` constructs `$op` at state 0 containing only initial arguments and state discriminant 0. Zero intra-frame self-references exist at construction time (`$op` has not yet run `poll`). Therefore moving an unpolled `$op` (`move op`, `Task.new(op)`, `join(op1, op2)`) cannot dangle any self-reference.
2. **Initiation of Self-References:** An async frame transitions past state 0 (and may construct internal frame loans) **only** inside `Operation.poll(pin self, cx)`. Thus, creating any intra-frame self-reference requires first executing a **pinning use** on some parent place $p$ holding $F$ (either `await p`, `p.poll(cx)`, `spawn_in(pin slot)` where `slot` holds $F$, or forwarding an existing pin-ref `r_0`).
3. **Well-Foundedness of the Pinned Address (P1):** By **Rule P1**, the pinning use on $p$ compiles only if $p$ is a **tracked place** — i.e., $p$'s storage is directly owned by a stack frame local/by-value param, a fixed field/array slot inside one, an `own Box` heap allocation (`*b`), or a dereferenced pin-ref `*r_0`. It cannot come from a dynamic indexing `&mut` (reallocated `ArrayList`) or untyped interior-mutability slot. Hence, $p$'s base backing storage lives at a fixed address $A$ as long as its owning stack frame / `own` box is live and unmoved.
4. **Inductive Preservation Under All Subsequent Operations (Before Drop):** Once $p$ enters `pinned_places` (or is accessed via `pin` param `pin-ref`), invariant $\mathcal{I}$ holds at every subsequent reachable program point prior to $p$'s drop:
   - *Control-flow joins:* Join takes set union, so if $p$ could be pinned along *any* path reaching program point $\ell$, `pinned(p)` holds at $\ell$.
   - *Direct or structural move:* Base move rule rejects `move p`, any move of an enclosing prefix struct/tuple containing $p$, any move of a sub-field of $p$, `memory::forget(move p)`, and thread-spawn `[move p]` closures (`E0211`).
   - *Aliased mutation via `&mut`:* Borrowing `&mut p` yields a `pin-ref`, which:
     - cannot be passed to any non-`pin` `&mut T` function (`memory::replace`, `memory::swap`, user mutators) (`E0211`);
     - cannot escape as a plain `&mut` return value via `from` (**Rule P3** propagates `pin-ref` to any returned `&mut Fixed` from a `pin` param);
     - cannot be smuggled inside structs, closures, enums, or generic containers (**Rule P4** bans storing pin-refs);
     - cannot move `*r` out through dereference (`E0211`).
   - *Box indirection:* If $p = *b$ (`own T`), `move b` moves only the heap pointer, leaving heap address $A = \text{addr}(*b)$ unchanged; **Rule P2** forbids moving a `Fixed` value out of `*b` anywhere in the program (including in callees taking `own T`), so `*b` remains at $A$ until overwritten/dropped in place.
   - *Bitwise duplication:* **Rule P5** guarantees `Fixed` is neither `Copy` nor `Plain` and rejected by safe transmute, so no un-tracked bitwise duplicate of $F$ can exist at another address $A' \ne A$.
5. **Discharge (Termination of Pin):** `pinned(p)` is cleared *only* at:
   - `p = new_val` (assignment overwrite), which first executes `drop_in_place(p)` at address $A$ before initializing `new_val` at $A$, OR
   - `p`'s owning scope exit (`drop_in_place(p)` at $A$ for stack locals or `own` box destruction).
   For external executors (`LocalExecutor.spawn_in(pin slot)`), `drop fn Task` unlinks the executor entry before `slot` frees/reuses $A$, so no thunk dereferences $A$ after drop. Inside the async frame itself, **L10.5** ensures `drop_async_frame` destroys borrowed slots in reverse declaration order (Audit #13) before lifting `E0209`, completing end-to-end safety. $\square$

---

## 8. Adversarial Test Matrix ($\ge 25$ Cases, Mapped to Audit Rows 1–20)

All rejection cases expect **`E0211`** (except P5 `E04xx`/trait rejection and `gen fn` `E0209`); all acceptance cases compile and run cleanly in both debug and release (`ASan` where applicable). Every reject probe must also fail on pre-L10.4 safety checks or serve as a guard test added alongside `L10.4`:

| # | Case ID | Audit Row / Rule | Shape Summary | Expected |
| --- | --- | --- | --- | --- |
| 1 | `pin_move_after_poll` | Row 1 | `op.poll(&mut cx); let op2 = move op;` | **Reject `E0211`** (note: pinned at poll) |
| 2 | `pin_move_after_await` | Row 1 | `var op = f(); await op; let op2 = move op;` (non-final / branch) | **Reject `E0211`** |
| 3 | `pin_move_enclosing_struct` | Row 2 | `struct Holder { op: Op; }` -> `h.op.poll(&mut cx); let h2 = move h;` | **Reject `E0211`** (prefix lookup) |
| 4 | `pin_move_enclosing_array` | Row 2 | `var ops: Op[2] = ...; ops[0].poll(&mut cx); let ops2 = move ops;` | **Reject `E0211`** |
| 5 | `pin_non_pin_mut_replace` | Row 3 | `op.poll(&mut cx); discard memory::replace(&mut op, f());` | **Reject `E0211`** |
| 6 | `pin_non_pin_user_helper` | Row 3 | `fn swapper(x: &mut Op)` without `pin` called with `&mut pinned_op` | **Reject `E0211`** |
| 7 | `pin_proj_fixed_vs_nonfixed` | Row 4 | `struct Pair { op: Op; n: i32; }` -> pin `p.op`, then `memory::replace(&mut p.n, 5)` | **Accept** (non-Fixed field becomes plain `&mut`) |
| 8 | `pin_proj_fixed_field_replace` | Row 4 | Same `Pair` -> `p.op.poll(&mut cx); discard memory::replace(&mut p.op, f())` | **Reject `E0211`** (`&mut p.op` stays pin-ref) |
| 9 | `pin_match_if_let_inherit` | Row 5 | `enum State { Running(Op), Done }` -> `if let op = &mut s { op.poll(&mut cx); }` then `move s` | **Reject `E0211`** (match/if-let propagates pin) |
| 10 | `pin_nested_child_op_frame` | Row 6 | Parent `struct Outer { inner: InnerOp; }` -> `outer.poll` pins inner; `move outer.inner` | **Reject `E0211`** (structural `Fixed`) |
| 11 | `pin_generic_maybe_fixed_unpin_call` | Row 7 | `fn bad<O: task::Operation>(pin x: &mut O)` calls `memory::replace(x, ...)` | **Reject `E0211`** (`O` is maybe-Fixed) |
| 12 | `pin_non_fixed_leaf_vs_task_slot` | §2.2 | `var s = Sleep.new(d); let s2 = move s;` (before poll) vs `var slot = Task.new(move s2); exec.spawn_in(&mut slot); let t2 = move slot;` | Pre-poll `move s` **Accept**; post-`spawn_in` `move slot` **Reject `E0211`** (`Task<O>` is `@task::fixed`) |
| 13 | `p1_vec_index_poll_then_push` | Row 8 / P1 | `var list = ArrayList<Op>.new(); ... list[0].poll(&mut cx); list.push(f());` | **Reject `E0211`** (`list[0]` is untracked `&mut` from index) |
| 14 | `p1_cell_deref_poll` | Row 8 / P1 | `let p: &mut Op = cell.get_mut(); p.poll(&mut cx);` | **Reject `E0211`** (`p` is plain `&mut`, not tracked place / pin-ref) |
| 15 | `p1_raw_ptr_and_untracked_safe_poll` | Row 8 / P1 | `unsafe { (*raw_op).poll(&mut cx); }` vs safe `holder.borrow_untracked_mut().poll(&mut cx)` (note: bare `*raw_op` outside `unsafe` fails unsafe-check `E0830` first) | **`unsafe` deref Accept** / safe untracked `&mut` **Reject `E0211`** |
| 16 | `p2_own_box_move_while_pinned` | Row 9 / P2 | `var b: own Op = new f(); (*b).poll(&mut cx); let b2 = move b; (*b2).poll(&mut cx);` | **Accept** (`own` box handle moves freely, heap `*b` unmoved) |
| 17 | `p2_own_box_unbox_move_rejected` | Row 9 / P2 | `fn steal(var b: own Op): Op { return move *b; }` | **Reject `E0211`** (Rule P2: never move `Fixed` out of `own`) |
| 18 | `p3_from_pin_param_return_launder` | Row 10 / P3 | `fn get_op(pin h: &mut Holder): &mut Op from h` -> `let r = get_op(&mut h); memory::replace(r, f())` | **Reject `E0211`** (`r` inherits pin-ref through `from`) |
| 19 | `p3_from_pin_param_nonfixed_ok` | Row 10 / P3 | `fn get_count(pin h: &mut Holder): &mut i32 from h` -> `memory::replace(get_count(&mut h), 1)` | **Accept** (`i32` is non-Fixed) |
| 20 | `p4_store_pin_ref_in_ref_struct` | Row 11 / P4 | `ref struct Hold { r: &mut Op; }` -> `fn bad(pin op: &mut Op) { let h = Hold { r: op }; }` | **Reject `E0211`** (pin-ref cannot be stored) |
| 21 | `p4_capture_pin_ref_in_closure` | Row 11 / P4 | `fn bad(pin op: &mut Op) { let c = fn [op](): void { ... }; }` | **Reject `E0211`** (pin-ref capture forbidden) |
| 22 | `p4_generic_select_mut_refs` | Row 11 / P4 | `select_refs(&mut pinned_a, &mut pinned_b)` storing `&mut Op` into generic pair | **Reject `E0211`** (pin-ref generic arg forbidden) |
| 23 | `p5_fixed_impl_copy_rejected` | Row 12 / P5 | `struct Bad impl Copy { op: MyAsyncOp; }` | **Reject `E04xx`** (`Fixed` cannot implement `Copy` or `Plain`) |
| 24 | `branch_maybe_pinned_join` | CFG join | `if (cond) { op.poll(&mut cx); } let x = move op;` | **Reject `E0211`** (branch union: maybe-pinned = pinned) |
| 25 | `overwrite_clears_pin_after_drop` | Row 15 | `op.poll(&mut cx); op = f(); let x = move op;` | **Accept** (`op = f()` drops old in place, resets state 0 unpinned) |
| 26 | `spawn_in_safe_no_move_after` | §6.3 | `var slot = Task.new(f()); exec.spawn_in(&mut slot); let s2 = move slot;` | **Reject `E0211`** (`spawn_in(pin slot)` compiles without `unsafe`; later move rejected) |
| 27 | `spawn_in_take_after_finish` | Row 19 | `exec.spawn_in(&mut slot); exec.run(); let res = slot.take();` | **Accept** (`Task.take(pin self)` works on pinned `slot`!) |
| 28 | `spawn_in_exec_move_ok_gen_keeps_e0209` | §6.3 & D1128 | Move `LocalExecutor` after `spawn_in(&mut slot)` -> **Accept** (heap entry header); `gen fn` self-borrow across `yield` -> **Reject `E0209`** | **Accept / `E0209`** |

---

## 9. Exact File Map (for L10.4 Implementation)

| File | Symbol / Region | Planned Change |
| --- | --- | --- |
| `src/crux.hpp` | `TypeTraits` (`:547`), `Parameter` (`:2180`) | Add `bool fixed = false` to `TypeTraits`; `bool pinning = false` to `Parameter`. |
| `src/parser.cpp` | Parameter modifier parser | Parse `pin` alongside `var` in parameter lists (and `pin self`). |
| `src/ast_codec.cpp` | `pack_traits` (`:55`), `unpack_traits` (`:120`), param codec | Serialize/deserialize `TypeTraits::fixed` and `Parameter::pinning`. |
| `src/checker.cpp` | Structural traits, receiver cap match, `from` | Compute structural `fixed` (`$op`, `@task::fixed`, aggregates); enforce P5 (`Copy`/`Plain` rejection); inherit `pin` on interface impl methods; propagate `pin`-capability checks on `pin` params. |
| `src/pinning.hpp`, `src/pinning.cpp` *(new)* | `check_pinning(Program&, Source&)` | Single shared post-check pass implementing `pinned_places` (`moved_at`-style prefix/extension), `pin_refs`, rules **P1–P5**, CFG join union, overwrite clearing, and `E0211` diagnostics with pinning-site notes. |
| `src/main.cpp` | Pipeline after `check_borrows` | Call `check_pinning(program, source)` after borrow-check in both `check` and `build`/`run` paths. |
| `src/diagnostic_index.inc` | `E0211` (`:46`), `E0209` (`:44`) | Activate `E0211` diagnostic message/chapter text; narrow `E0209` description ahead of L10.5 (`async_transform.cpp` keeps `E0209` gated for `async fn` until L10.5 lands reverse-drop verification). |
| `src/formatter.cpp`, `tools/fmt-cx/writer.agni` | Parameter prefix spacing | Emit `pin` before parameter name / `self` cleanly (`agni fmt` round-trip). |
| `stdlib/std/task.agni` | `Operation.poll` (`:263`), `Join`/`Join3`/`Select.poll` (`:728,795,872`) | Mark `pin self: &mut Self`. |
| `stdlib/std/task/local.agni` | `Task<O>` (`:25`), `Task.take` (`:77`), `LocalExecutor.spawn_in` (`:132`), heap entry header | Annotate `Task<O>` `@task::fixed`; `Task.take(pin self)`; move `entries` behind heap-owned table header so `Link.owner` is executor-move-safe; drop `unsafe` from `spawn_in(self: &mut Self, pin slot: &mut Task<O>)`; optional debug address stamp assert in `poll_task`. |
| `tests/fixtures/**`, `tests/std_os/**`, `examples/async/frame_loop.agni`, `docs/manual/26-async.md` | `spawn_in` call sites | Remove `unsafe { ... }` wrappers around `LocalExecutor.spawn_in`. |
| `tests/test_compiler.py` *(new `test_async_pin`)* | `test_async_pin` matrix | Implement the 28-case debug+release adversarial matrix (§8); run ASan suite. |
