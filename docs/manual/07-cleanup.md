# Cleanup: `defer` and destructors

Crux cleans up deterministically, at scope exit, in reverse order: the C++ / Rust RAII model, plus Go-style
`defer` for one-off actions. There is no `finally` and no garbage collector.

## `defer`

`defer call(...);` registers a call that runs when the enclosing block exits, however it exits (falling off
the end, `return`, `break`, `continue`, or an error propagated by `try`). Deferred calls run in reverse
registration order.

```crux run expect-exit=12
module cleanup::order;

struct Log {
    digits: i32;
}

fn Log.push(self: &mut Log, digit: i32) {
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

- The arguments (and the receiver borrow) are evaluated when `defer` runs; only the call waits for the block
  exit. `digits` is 1 inside the block and 12 after it.
- The captured borrow stays live until the block exits, even past the binding's last use. If a deferred
  method writes `log.digits`, another read or write of that field in the same block is `E0202`.
  A method with an `&mut` receiver can also have a shared loan on a field it only reads. The compiler
  uses the method's receiver view to distinguish these cases. The diagnostic points to the conflicting
  access and names the loan held by `defer`. Use disjoint fields or a nested block to end the loan sooner.
- A deferred call may not fail: deferring a call that returns `T fails E` is `E0303` (chapter 9).

## Destructors: `drop fn`

A struct gets a destructor with `drop fn Type(self: &mut Type)`. It runs once, when the owner's scope ends
(or when a `var` holding it is overwritten), after which the struct's own fields are cleaned up in reverse
declaration order.

```crux run expect-exit=42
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

fn Resource.add(self: &mut Resource, amount: i32) {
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

```crux expect-error=E0206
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

```crux expect-error=E0102
module cleanup::owned_receiver;

struct File { handle: i32; }
drop fn File(self: File) {}

fn main() {}
```

The destructor itself also has to leave owned fields in place.

```crux expect-error=E0206
module cleanup::drop_field;

struct File { buffer: own i32; }
fn take(buffer: own i32) {}

drop fn File(self: &mut File) {
    take(move self.buffer);
}

fn main() {}
```

## Scope-exit order

At the end of a block, locals and deferred calls are undone in one sequence: the reverse of the order they
were declared or registered. A moved-out local is skipped (its new owner cleans it up). `cruxc run
--trace-resources` prints each cleanup step on stderr, which helps when the order matters.

## Exit and cleanup behavior matrix

Every value category follows one deterministic rule across block exits, error propagation, async cancellation,
panics, and threads (see [closures](18-closures.md#choosing-a-callback-form) for callable choice rules):

| Value \ exit | Fallthrough | `return` | `try` error | `break` / `continue` | Panic | Async cancel (drop op) | Thread exit |
|---|---|---|---|---|---|---|---|
| Owned with `drop fn` | Runs (reverse registration) | Runs | Runs | Runs | No unwind (process terminates) | Runs | Joined/scoped drops; detached process end skips |
| Moved-out value | None here (duty moved) | Same | Same | Same | — | Same | Same |
| Partially moved | Remaining fields drop | Drops | Drops | Drops | No unwind | Per-slot flags drop | Drops |
| Partially constructed | Initialized fields drop | Drops | Drops (`try` in field init) | Drops | No unwind | Drops | Drops |
| Lazy `defer` | Runs in reverse registration order | Runs | Runs | Runs | No unwind | Runs (`E0901` in `async fn` today) | Runs on thread fn exit |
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
| Cancellation before starting, at `await` or after `yield` | Run rollback once. Reject the frame if the value lacks a destructor. |
| Panic | The process terminates without unwinding. |

```crux run expect-exit=0
module cleanup::linear_txn;

struct Ledger {
    total: u32;
}

linear struct Txn {
    amount: u32;
}

fn Txn.open(amount: u32): Txn {
    return Txn { amount: amount };
}

fn Txn.commit(self: Txn, ledger: &mut Ledger) {
    ledger.total += self.amount;
}

fn pay(amount: u32, ledger: &mut Ledger): u32 fails u32 {
    let txn = Txn.open(amount);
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

```crux expect-error=E0208
module cleanup::linear_lost;

linear struct Txn {
    amount: u32;
}

fn Txn.commit(self: Txn) {
}

fn main() {
    let txn = Txn { amount: 1 };
}
```

`discard`, overwriting a pending value, `new` of one, and storing over one through a reference are `E0208`
too. A linear value cannot be forgotten with `memory::forget` (`E0102`). A generic parameter
must declare `<linear T>` to accept a linear argument (`E0126`).
