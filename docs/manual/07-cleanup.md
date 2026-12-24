# Cleanup: `defer` and destructors

Agni cleans up deterministically at scope exit in reverse registration order: the C++ / Rust RAII model via `drop fn`, block-scoped lazy `defer` for one-off actions, and `linear` types for finishing steps that must never be skipped. There is no `finally`, no `errdefer`, and no garbage collector.

## Mental Model

Think of cleanup as a **unified undo stack** attached to every lexical block `{ ... }`:

- Every initialized variable with cleanup and every `defer` statement pushes an entry onto that block's undo stack in the order execution reaches it.
- When control leaves the block—whether by falling off the end, `return`, `break`, `continue`, or propagating an error with `try`—the undo stack runs in **reverse order** (last registered, first cleaned up).
- If a variable was moved out earlier (`move x`), its entry is disarmed (via a static flag or compiler-inserted drop flag for conditional moves), so its new owner cleans it up once.
- When `return expr;` runs, `expr` is evaluated *before* the block's undo stack executes, so local destructors and `defer` statements clean up after the return value is already computed.

### Which cleanup tool to use

| Job | Tool | Runs on | Can fail (`fails`)? |
|---|---|---|---|
| Routine resource release (close fd, free memory, unlock) | `drop fn Type(self: &mut Type)` | Every exit (normal, `try`, cancel) | No (`E0210`) |
| Ad-hoc or local scope cleanup | `defer stmt;` / `defer { ... }` | Every exit of enclosing `{ ... }` | No `try` out; handle results inside |
| Protocol that must commit or flush | `linear struct` / `linear enum` | Explicit consumer on success; `drop fn` on error/cancel | Consumer method may return `fails` |

## Why This Design

- **Why lazy block-scoped `defer` instead of Go's eager function-scoped `defer`?** Go evaluates `defer` arguments immediately when registered and delays execution until the whole function returns. In a borrow-checked language, evaluating `defer b.flush()` eagerly would lock a `&mut b` loan for the rest of the block, blocking `b.push(x)` right below it! Evaluating `defer` lazily at block exit lets `defer b.flush(); b.push(x);` compile cleanly and keeps cleanup tightly scoped to `{ ... }` blocks (including loops and conditionals).
- **Why no `errdefer`?** Zig needs `errdefer` because it has neither RAII destructors nor linear types. In Agni, automatic rollback on error exits comes from `drop fn` on owned or `linear` values, or from a `defer` checking a `var committed = false;` flag set right before returning `ok(...)`. Writing `errdefer` produces `E0003` with a hint pointing to those patterns.
- **Why `linear` types instead of RAII alone?** C++ destructors and Rust `Drop` run silently at scope exit and cannot propagate errors (`io::Error` during `flush` or SQL `COMMIT`). `linear` types turn "you forgot to call `.finish()` or `.commit()`" into a compile error on success paths while still allowing automatic rollback on `try` errors and async cancellation.
- **Why panics abort without unwinding:** Unwinding through destructors adds binary bloat, hidden control-flow edges, and FFI hazards across C boundaries. Panicking in Agni aborts the process immediately.

## Coming from C, C++, and Rust

| Concept | C | C++ | Rust | Agni |
|---|---|---|---|---|
| Automatic cleanup | None (`goto cleanup` by hand) | Destructor `~T()` (RAII) | `Drop::drop(&mut self)` | `drop fn T(self: &mut T)` |
| Ad-hoc cleanup | `goto cleanup` / `__attribute__((cleanup))` | Scope guard class | `scopeguard` crate | Built-in lazy `defer stmt;` / `defer { ... }` |
| Error-only cleanup | Separate `goto err` label | `std::uncaught_exceptions()` | `Drop` + disarm flag | `drop fn` + `linear`, or `defer` + success flag (no `errdefer`) |
| Must-consume / must-finish | None | None | `#[must_use]` (warning only; still drops!) | `linear struct` / `linear enum` (`E0208` hard error) |
| Panic / exception cleanup | `abort()` | Stack unwinding (runs destructors) | Unwind (default) or abort | Process terminates (no unwind) |

## `defer`

`defer stmt;` or `defer { ... }` registers code to run lazily when the enclosing lexical block exits, however it exits (falling off the end, `return`, `break`, `continue`, or an error propagated by `try`). Deferred statements and local destructors run in reverse registration order.

```agni run expect-exit=12
module cleanup::order;

struct Log {
    digits: i32;
}

mut fn Log.push(digit: i32) {
    self.digits = self.digits * 10 + digit;
}

fn main(): i32 {
    var log = Log { digits: 1 };
    {
        defer log.push(2);
    }
    return log.digits;
}
```

- **Lazy (exit-time) evaluation:** Both the receiver and arguments of `defer` are evaluated when the block exits, not when `defer` is reached. Because no borrow is locked at registration, you can register cleanup first and keep mutating the resource in the same block:

```agni run expect-exit=42
module cleanup::defer_use_after;

struct Buffer {
    total: i32;
}

mut fn Buffer.push(n: i32) {
    self.total += n;
}

mut fn Buffer.flush() {
    self.total += 40;
}

fn main(): i32 {
    var buf = Buffer { total: 0 };
    {
        defer buf.flush();
        buf.push(2); // allowed: `defer` evaluates `buf.flush()` at block exit
    }
    return buf.total;
}
```

- **Snapshotting and live references:** Because `defer` reads variables as they stand at exit, snapshot a value in a `let` beforehand if cleanup needs the earlier value. Conversely, if `defer` uses a reference variable `r = &x`, `r`'s last use is at block exit—so mutating `x` before exit still conflicts (`E0202`). Moving a variable that `defer` uses at exit is `E0201`.

```agni expect-error=E0202
module cleanup::defer_ref_conflict;

fn main(): i32 {
    var x = 1;
    let r = &x;
    defer {
        discard *r;
    }
    x = 2; // E0202: `r` is still used by `defer` at block exit
    return 0;
}
```

- **Control flow and errors inside `defer`:** A `defer` body cannot jump out of the enclosing scope (`return`, `break`, or `continue` targeting an outer loop is `E0106`), and it cannot propagate errors with `try` (`E0303`). Any `Result` produced inside `defer` must be handled or explicitly `discard`ed (`E0301`).
- **Async `defer`:** Sync `defer` works inside `async fn` (even across `await`), and `defer await expr;` registers an asynchronous cleanup step that runs on normal return and cancellation exits (see [chapter 26](26-async.md)).

```agni expect-error=E0303
module cleanup::defer_try;

enum Fail {
    bad,
}

fn risky(): i32 fails Fail {
    return err(Fail::bad);
}

fn run(): i32 fails Fail {
    defer {
        let _x = try risky();
    }
    return ok(0);
}

fn main(): i32 {
    return 0;
}
```

## Destructors: `drop fn`

A struct gets a destructor with `drop fn Type(self: &mut Type)`. It runs once, when the owner's scope ends
(or when a `var` holding it is overwritten), after which the struct's own fields are cleaned up in reverse
declaration order.

```agni run expect-exit=42
module cleanup::destructor;

struct Counter {
    value: i32;
}

struct Resource {
    counter: own Counter;
    finished: bool;
}

drop fn Resource(self: &mut Resource) {
    self.finished = true;
}

mut fn Resource.add(amount: i32) {
    self.counter.value += amount;
}

fn main(): i32 {
    var resource: Resource = {
        counter: new Counter { value: 40 },
        finished: false
    };
    {
        defer resource.add(2);
    }
    return resource.counter.value;
}
```

- `Resource` has a destructor, so it is a move type (chapter 5) and cannot be copied.
- The `own Counter` field is freed automatically after the destructor body; the destructor never frees fields
  by hand.
- A destructor may change fields but may not replace `self` as a whole, and it may not fail (`E0210`).
- A struct with a destructor cannot be partly moved: `move resource.counter` is `E0206`.
- An enum takes a destructor the same way (`drop fn Handle(self: &mut Handle)`, `Self` on a generic
  enum); it runs before the payload drops. A variant arm of an owned match (`match (move h)`) would take
  the value apart and skip it, so it is `E0206`: match a borrow (`match (&h)`) instead.

```agni expect-error=E0206
module cleanup::no_partial;

struct Counter {
    value: i32;
}

struct Resource {
    counter: own Counter;
}

drop fn Resource(self: &mut Resource) {
}

fn take(counter: own Counter): i32 {
    return counter.value;
}

fn main(): i32 {
    let resource: Resource = { counter: new Counter { value: 1 } };
    return take(move resource.counter);
}
```

The receiver is an exclusive borrow. A by-value parameter would try to
take ownership of the value during its own cleanup.

```agni expect-error=E0102
module cleanup::owned_receiver;

struct File { handle: i32; }
drop fn File(self: File) {}

fn main() {}
```

The destructor itself also has to leave owned fields in place.

```agni expect-error=E0206
module cleanup::drop_field;

struct File { buffer: own i32; }
fn take(buffer: own i32) {}

drop fn File(self: &mut File) {
    take(move self.buffer);
}

fn main() {}
```

## Scope-exit order

### Deterministic destruction order

1. **Block undo stack (LIFO interleaving):** Live locals with cleanup and `defer` statements share a single stack per lexical block `{ ... }` and execute in exact reverse registration order on fallthrough, `return`, `break`, `continue`, and `try` error exits.
2. **Return evaluation:** `return expr;` evaluates `expr` *before* running the block's undo stack.
3. **Struct and enum teardown:** `drop fn` runs *first* on the intact value, followed by struct fields in reverse declaration order (or the active enum payload).
4. **Condition / scrutinee temporaries:** `if (cond)` and `if let name = ..` drop temporaries before entering either arm, whereas `match` and `if let .variant = ..` keep scrutinee temporaries alive through the matched arm (see [chapter 8](08-optionals-enums.md)).
5. **Conditional moves:** A `MaybeMoved` local carries a compiler-inserted drop flag so cleanup runs only if the moving branch did not execute.

Run `agni run main.agni --trace-resources` to see each cleanup step on stderr.

### `drop fn` restrictions

| Constraint | Code | Reason |
|---|---|---|
| Receiver must be `self: &mut Self` | `E0102` | By-value `self` would recurse on its own drop |
| Cannot declare `fails` or return a value | `E0210` | Destructors run on every exit and cannot propagate errors |
| Cannot replace `*self` (directly or via helper) | `E0210` | Replacing `self` would drop/overwrite mid-teardown |
| Cannot move fields out of `self` | `E0206` | Remaining field teardown expects intact fields |
| Cannot be declared on `c struct` / `c union` | `E0609` | C ABI records carry no automatic Agni drop glue |

## Exit and cleanup behavior matrix

Every value category follows one deterministic rule across block exits, error propagation, async cancellation,
panics, and threads (see [closures](18-closures.md#choosing-a-callback-form) for callable choice rules):

| Value \ exit | Fallthrough | `return` | `try` error | `break` / `continue` | Panic | Async cancel (drop op) | Thread exit |
|---|---|---|---|---|---|---|---|
| Owned with `drop fn` | Runs (reverse registration) | Runs | Runs | Runs | No unwind (process terminates) | Runs | Joined/scoped drops; detached process end skips |
| Moved-out value | None here (duty moved) | Same | Same | Same | — | Same | Same |
| Partially moved | Remaining fields drop | Drops | Drops | Drops | No unwind | Per-slot flags drop | Drops |
| Partially constructed | Initialized fields drop | Drops | Drops (`try` in field init) | Drops | No unwind | Drops | Drops |
| Lazy `defer` | Runs in reverse registration order | Runs | Runs | Runs | No unwind | Runs (`defer` & `defer await`) | Runs on thread fn exit |
| Linear with destructor | `E0208` unless consumed | Success: `E0208`; literal `return err`: destructor runs | Destructor runs (rollback) | `E0208` unless consumed | No unwind | Destructor runs (rollback) | `JoinHandle<linear R>` must be joined |
| Linear without destructor | `E0208` unless consumed | `E0208` unless consumed | `E0208` unless consumed | `E0208` unless consumed | No unwind | `E0208` if live at cancellable suspension | Must be joined |
| Borrowed value | Local loans end at last use | Returned loans follow `from` | Error loans follow contract | Exiting local loans end | — | Frame loans end after cleanup | Scoped loans end after join |
| `own FnOnce` not called | Captures drop once | Captures drop | Captures drop | Captures drop | No unwind | Captures drop | Captures drop |
| `&mut FnOnce` / `&mut FnMut` not called | Caller drops captures | Caller drops | Caller drops | Caller drops | No unwind | Caller drops | Caller drops |
| Guard (`@task::not_across_await`) | Unlocks | Unlocks | Unlocks | Unlocks | No unwind | Error if live across `await` | Unlocks |
| `Uninit<T>` / `memory::forget` | Never drops (non-linear only) | Same | Same | Same | — | Same | Same |

Documented exceptions:
- `memory::forget` skips destructors on non-linear values (`E0102` on linear).
- Destructuring `let T { .. } = move v;` in `T`'s defining module skips `T`'s `drop fn`.
- `process::exit`, panics, and detached threads at process end do not unwind stack or heap locals.
- Returning a failing helper (`return sub();`) with an unconsumed linear variable is a success-path exit (`E0208`); unwind explicitly via `let r = sub();` or `try`.

## Linear types: cleanup that must not be skipped

A destructor runs on every exit, so it cannot report failure. When the finishing step can fail (flush a
buffer, commit a transaction), declare the type `linear struct`: each value must be *consumed* before every
success exit of its scope, by a move into a by-value parameter or field, a `return`, or a by-value `self`
method declared in the type's module (its consumers). Forgetting the step is a compile error (`E0208`), not a
silent drop. On an error exit (`try`, `return err(..)`) a live linear value is cleaned up normally.

Cancelling an operation or dropping an unfinished generator also takes an error exit.
Each live linear value must have a synchronous `drop fn` for rollback (E0208).
This includes arguments before the body starts and values still owned by the frame
when it suspends. A value already consumed needs no rollback. Normal completion
still requires explicit consumption.

For example, an `ArrayList<Ticket>` can store tickets behind a pointer. Its
destructor drops the elements, so a linear `Ticket` must have its own rollback
destructor if the list survives a suspension. The compiler cannot prove a list
is empty by inspecting its length. Finish the list before suspending if its
elements have no rollback.

| Exit | Duty for a live linear value |
|---|---|
| Normal scope exit, successful return, loop exit | Consume it explicitly. |
| Failed `try` or `return err(..)` | Run normal cleanup. |
| Cancellation before starting or at `await` | Run rollback once. Reject the frame if the value lacks a destructor. |
| Panic | The process terminates without unwinding. |

```agni run expect-exit=0
module cleanup::linear_txn;

struct Ledger {
    total: u32;
}

linear struct Txn {
    amount: u32;
}

fn Txn::open(amount: u32): Txn {
    return Txn { amount: amount };
}

move fn Txn.commit(ledger: &mut Ledger) {
    ledger.total += self.amount;
}

fn pay(amount: u32, ledger: &mut Ledger): u32 fails u32 {
    let txn = Txn::open(amount);
    if (amount > 100) {
        return err(amount); // error exit: txn is cleaned up normally
    }
    (move txn).commit(ledger);
    return ok(amount);
}

fn main(): u32 {
    var ledger = Ledger { total: 0 };
    match pay(40, &mut ledger) {
        ok(v) => {}
        err(e) => {}
    }
    match pay(500, &mut ledger) {
        ok(v) => {}
        err(e) => {}
    }
    return ledger.total - 40;
}
```

Dropping one on a success path is rejected, with a hint naming the consumers:

```agni expect-error=E0208
module cleanup::linear_lost;

linear struct Txn {
    amount: u32;
}

move fn Txn.commit() {
}

fn main() {
    let txn = Txn { amount: 1 };
}
```

`discard`, overwriting a pending value, `new` of one, and storing over one through a reference are `E0208`
too. A linear value cannot be forgotten with `memory::forget` (`E0102`).

### `E0126` vs. `E0208` and generic linear admission

| Code | Meaning | Typical fix |
|---|---|---|
| `E0126` | Generic parameter does not admit linear types (e.g. `fn id<T>(x: T)`) or concrete/non-index linear associated type | Declare `<linear T>` on the generic parameter |
| `E0208` | Linear obligation dropped, overwritten, discarded, `new`-allocated, passed through a non-consuming exit (`return sub();`), or live across `await` without a rollback `drop fn` | Consume explicitly via move/consumer method, or add rollback `drop fn` |

Inside `std::result`, only the fail-closed allowlist of consuming methods that never silently drop `T` admits a `linear T` ok payload (`Result.ok`, `Result.unwrap_or_else`, `Result.expect`, `Result.map_err`, `Result.or_err`, `Result.map`, `Result.and_then`, `Result.or_else`). Non-consuming or payload-dropping methods (`is_ok`, `is_err`, `err`, `unwrap_or`) stay non-linear (`E0126`). See [chapter 9](09-errors.md).

## Counter-Intuitive Behavior & Watch-Outs

- **`return` evaluates its expression before `defer` runs:** Because the return value is evaluated first, mutating a returned local inside `defer` does not change the returned value:

```agni run expect-exit=1
module cleanup::defer_return_order;

fn compute(): i32 {
    var x = 1;
    defer {
        x = 42; // runs after `x` (1) is already captured for return
    }
    return x;
}

fn main(): i32 {
    return compute();
}
```

- **Error-only cleanup without `errdefer`:** Use a `var committed = false;` flag checked inside `defer`, or a `linear` guard with a `drop fn` rollback:

```agni run expect-exit=10
module cleanup::error_flag;

enum Boom {
    fail,
}

fn step(ok_flag: bool): i32 fails Boom {
    if (!ok_flag) {
        return err(Boom::fail);
    }
    return ok(1);
}

fn work(succeed: bool, rolled_back: &mut i32): i32 fails Boom {
    var committed = false;
    defer {
        if (!committed) {
            *rolled_back += 10;
        }
    }
    let _v = try step(succeed);
    committed = true;
    return ok(1);
}

fn main(): i32 {
    var rolled_back = 0;
    discard work(false, &mut rolled_back);
    return rolled_back;
}
```

- **Commit without triggering a `linear` rollback `drop fn`:** When a `linear struct` has a rollback `drop fn` (for `try` / `return err` / async cancellation), a normal consuming method `fn Txn.commit(self: Txn)` still runs `Txn`'s `drop fn` when `commit` returns! To commit *and* skip the rollback destructor, destructure `self` inside `Txn`'s defining module:

```agni run expect-exit=42
module cleanup::linear_rollback_commit;

linear ref struct Txn {
    amount: i32;
    out: &mut i32;
}

drop fn Txn(self: &mut Txn) {
    *self.out -= self.amount; // rollback if error exit or cancelled
}

move fn Txn.commit() {
    *self.out += self.amount;
    let Txn { amount: _a, out: _o } = move self; // skips `Txn` drop fn
}

fn run(fail_midway: bool, balance: &mut i32): i32 fails i32 {
    let txn = Txn { amount: 42, out: move balance };
    if (fail_midway) {
        return err(1); // error exit runs rollback `drop fn`
    }
    (move txn).commit();
    return ok(0);
}

fn main(): i32 {
    var balance = 100;
    discard run(true, &mut balance); // balance: 100 - 42 = 58
    discard run(false, &mut balance); // balance: 58 + 42 = 100
    return balance - 58;
}
```

- **`return sub();` is a success exit for `linear` values (`E0208`):** Only a failing `try` or a literal `return err(...)` counts as an error exit that triggers automatic cleanup of live `linear` locals. Writing `return sub();` triggers `E0208` even when `sub()` fails at runtime—write `let v = try sub(); return ok(v);` or consume the linear value before calling `sub()`.
- **Indirect `*self = ...` inside `drop fn` (`E0210`):** A destructor cannot replace `*self` directly or by passing `self` to a helper function that reassigns its `&mut T` parameter (`E0210`).
- **Generic linear containers (`ArrayList<linear T>`):** Calling `.destroy_empty()` is required to consume an `ArrayList` holding linear elements—and unlike compile-time `E0208`, forgetting to pop all elements beforehand traps at runtime (`P0009`).
- **Async cancellation requires rollback `drop fn` (`E0208`):** Any `linear` value still live across `await` must declare a `drop fn` so cancellation can roll it back (`E0208` otherwise).
