# Async: `std::task`, `async fn`, `await`

An operation is a value that finishes by being polled (docs/architecture/async.md). `poll`
returns `Poll.ready` with the result, or `Poll.pending` after arranging for the context's
`Waker` to fire. Nothing runs by itself: an executor polls. `std::task::block_on(op)` parks on OS
primitives (`WaitOnAddress` / futex; use `block_on_spin` for explicit spin loops); `std::task::reactor::OsReactor.block_on(op)` sleeps in the OS between polls
(Windows `WaitForMultipleObjectsEx`, Linux epoll). Nothing here is linked unless a program
imports it.

## Mental model: state machines, polling, pinning, and cancellation

Unlike an OS thread (which carries a 2 MiB kernel-scheduled stack), an `async fn` compiles into a
**plain struct**—a state machine that lives inline inside the caller's stack frame, a `Task<O>`,
or an explicit heap buffer (`erased::boxed`).

```text
  let op = fetch(&sock);       ──▶ constructs state machine ($state = 0), runs 0 lines of body
  task::block_on(move op)      ──▶ calls op.poll(&mut cx)  [pins op in place!]
        │
        ├──▶ hits `await child` ─▶ if child returns Poll.pending:
        │                             1. leaf registered cx.waker() with OsReactor / timer heap
        │                             2. frame saves $state + live locals + child
        │                             3. returns Poll.pending (zero thread stack used!)
        └──▶ waker fires ────────▶ executor calls op.poll(&mut cx) ─▶ resumes at saved $state
```

Four rules make this mental model click:

1. **Zero work until polled.** Calling `fetch()` returns an unpolled `Operation` holding its
   by-value arguments and borrows. Dropping it before polling cancels it cleanly without running
   the body.
2. **Cooperative suspension at `await` only.** An async task only yields control at `await` points.
   CPU-heavy loops without `await` starve sibling tasks on a single-threaded `LocalExecutor`.
3. **Flow-based pinning (`pin self`).** Once `poll` or `LocalExecutor.spawn_in` runs, the frame
   may store self-references (like a local buffer `var buf: u8[4096]` sliced across an `await`).
   The borrow checker marks that storage *pinned* so moving or overwriting it fails with `E0211`.
4. **Synchronous cancellation by drop (`E0208`) + optional `defer await`.** Dropping an unfinished
   operation cancels it immediately, running destructors in LIFO order for only the `$live` locals
   and active child at the suspended `$state`. Because cancellation is a rollback exit, any
   `linear` value live across a cancellation point needs a synchronous `drop fn` (`E0208`).

## Why this design

- **Flow-based `pin` (`pin self`, `E0211`) instead of Rust's `Pin<&mut Self>` + `Unpin`.** In Rust,
  self-referential futures force callers to wrap pointers in `Pin<Box<F>>` / `pin!` and use macros
  (`pin-project`) to access fields. In Crux, pinning is a *compile-time flow fact* tracked by the
  borrow checker: `Operation.poll(pin self: &mut Self, ...)` and `LocalExecutor.spawn_in(pin slot)`
  pin the caller's place in situ with zero wrapper types and zero `unsafe`, while `gen fn`
  (`Iterator.next(&mut self)`) stays unpinned (`E0209`) so iterators can always move freely.
- **No hidden heap allocation.** C#, Kotlin, and JavaScript allocate every async frame on the heap;
  Go allocates dynamic goroutine stacks. Crux keeps every `async fn` inline by default so game
  engines and network servers can run frame loops with flat zero-allocation counts (`LocalExecutor` +
  `ErasedOp.in_buffer`), opting into `std::task::erased::boxed` only for recursion or dynamic lists.
- **Linear rollback at cancellation points (`E0208`) and single-statement `defer await`.** A
  destructor runs synchronously, so linear resources held across `await` (or passed by value before
  the first poll) must provide a synchronous rollback `drop fn` (`E0208`), while explicit async
  teardown such as `AsyncTlsStream.close_notify()` uses `defer await expr;` (shielded under grace).
- **Separate `@task::not_across_await` (`E0923`) and `@task::local` / `@task::no_share` (`E0865`).**
  Holding a `MutexGuard` across `await` risks deadlocking the executor thread, while holding a
  `Shared<T>` breaks `Transfer` if a task migrates between worker threads. Both are caught at
  compile time at the exact `await` site.

## Coming from C / C++ / Rust

| Concept | C++20 Coroutines | Rust (`async` / `tokio`) | Go | Crux (`std::task` / `async fn`) |
|---|---|---|---|---|
| Frame allocation | heap by default (HALO opt) | inline `Future` (user boxes) | growable heap stack | inline `Operation` (`erased::boxed` opt-in) |
| Self-referential borrows | manual frame lifetime | `Pin<&mut Self>` + `Unpin` | safe (stack copies/GCs) | flow-based `pin self` (`E0211`, no `Pin` type) |
| Generators vs async | `co_yield` / `co_await` | unstable `gen` / `Future` | channels / iterators | `gen fn` (`&mut self`, `E0209`) vs `async fn` (`pin self`) |
| Cancellation | destroy `coroutine_handle` | drop `Future` (sync `Drop`) | `context.Context` (manual) | drop `Operation` (linear rollback `E0208`) + `defer await` + `CancelScope` / `Context` |
| Lock across suspend | UB / deadlock | `Send` error on `MutexGuard` | allowed (blocks M:N thread) | compile error `@task::not_across_await` (`E0923`) |
| Thread safety check | none | `Send` + `Sync` across `.await` | runtime race detector | `Transfer` + `Share` across `await` (`E0865`) |
| Recursion | heap frame | `Box::pin(...)` | normal stack growth | `std::task::erased::boxed(...)` (`E0901` unboxed) |

## Leaves: `task::Operation`

A leaf implements `task::Operation` by hand, polling with `cx: &mut task::Cx` (re-exporting
`Waker` from `std::task::waker`; distinct from cancellation's `std::context::Context`). A native
wake source registers through `cx.register(&handle)`; dropping the returned registration deregisters
it, so cancelling an operation is dropping it. `timer::sleep(d)` is such a leaf:

```crux run expect-exit=0
module manual::async_leaf;

import std::task;
import std::task::reactor::OsReactor;
import std::task::timer;
import std::time::Duration;

fn main(): i32 {
    // No reactor in the context: the sleep blocks in place.
    if (task::block_on(timer::sleep(Duration.from_millis(1))) != null) {
        return 1;
    }
    match OsReactor.new() {
        ok(reactor) => {
            var r = move reactor;
            match r.block_on(timer::sleep(Duration.from_millis(1))) {
                ok(error) => {
                    if (error != null || r.len() != 0) {
                        return 2;
                    }
                },
                err(e) => {
                    return 3;
                },
            }
        },
        err(e) => {
            return 4;
        },
    }
    return 0;
}
```

## `async fn` and `await`

A call of an `async fn` returns a noncopyable operation and runs nothing. `await op` inside an
`async fn` finishes `op`: an `async fn` call or any `task::Operation` value. A fallible
operation (`R fails E`) awaits to a result, so `try await f()` propagates its error. `build`
compiles an `async fn` to a state machine: its locals live in the operation frame, each `await`
is a resume point. Dropping an operation before it is ready (cancellation) drops exactly the
locals and pending child operation alive at its last suspension; polling one again after it
returned `ready` panics (P0012).

Cancellation is an error exit for [linear values](07-cleanup.md#linear-types-cleanup-that-must-not-be-skipped).
An unpolled operation already owns its by-value arguments. At each suspension it
also owns any initialized locals and its pending child. Every live linear value
needs a synchronous rollback destructor (E0208). This rule also applies to local
operations and to generators before the first `next` and after each `yield`.

For example, `take(move ticket, await one())` suspends before `take` receives
the ticket. If rollback is impossible, finish the ticket in a separate statement
before awaiting, or create it after the await. Calling an async function that
takes the ticket by value also requires rollback because the caller can drop
the operation immediately.

An operation can acquire a linear value inside its body even when the caller
passes no arguments. Every generated operation and generator therefore reserves
its cleanup, including one with a trivial body. You can move it into a container
that drops its contents. You cannot pass it or that container to
`memory::forget` (E0102) or safely write it to `Uninit` (E0830).

```crux
module manual::async_fn;
import std::task;

enum LoadError { missing }

async fn size(n: u32): u32 fails LoadError {
    if (n == 0) {
        return err(.missing);
    }
    return ok(n * 2);
}

async fn total(): u32 fails LoadError {
    let a = try await size(20);
    let b = try await size(1);
    return ok(a + b);
}

fn main() {}
```

`await` outside an `async fn` is E0920; awaiting something that is not an operation is E0921:

```crux expect-error=E0920
module manual::await_sync;
import std::task;

async fn one(): u32 {
    return 1;
}

fn main() {
    let x = await one();
}
```

```crux expect-error=E0921
module manual::await_value;
import std::task;

async fn twice(n: u32): u32 {
    return await n;
}

fn main() {}
```

### Moving an operation between threads

An async call stores its arguments immediately. A worker may receive the operation
before the first poll, so every parameter must implement `Transfer` for the operation
to implement it. The same rule applies independently to `Share`. A receiver counts as
a parameter. A call to `thread::start` that captures a non-transferable operation
fails with E0863.

The body must keep those promises whenever it can suspend. The compiler checks all
bindings still in scope at each `await`, including any that only need cleanup, and the
pending child. A mismatch produces E0865. End the binding's scope before suspension,
use a thread-safe value or declare the operation local. A local operation has neither
marker and can run on the calling thread.

Use `@task::no_share` for a frame that owns an exclusive resource, such as a SQL cursor,
and may still move between threads. This annotation withholds `Share` only. Every
parameter and retained value still needs `Transfer` for handoff. Choose at most one
of these annotations and place it before the declaration, including any `pub` modifier.

```crux
module manual::local_task;
import std::shared::Shared;
import std::task;

async fn one(): i32 { return 1; }

@task::local
async fn total(): i32 {
    let n = Shared.new(41);
    let delta = await one();
    return *n.get() + delta;
}

fn main() { discard task::block_on(total()); }
```

### Borrowed parameters

An `async fn` may take borrows. The operation a call returns holds every borrowed argument's
loans until it is finished or dropped, like a `ref struct`: the caller cannot touch the borrowed
place while the operation lives (E0202), and an executor takes it as a `ref` generic
(`block_on<ref O: Operation>`).

```crux
module manual::async_borrow;
import std::task;

struct Swapchain {
    frames: u32;
}

async fn present(s: &mut Swapchain, n: u32): u32 {
    s.frames = s.frames + n;
    return s.frames;
}

async fn twice(s: &mut Swapchain): u32 {
    let a = await present(s, 1);
    let b = await present(s, 10);
    return a + b;
}

fn main() {
    var s = Swapchain { frames: 0 };
    let op = twice(&mut s);
    let total = task::block_on(move op);
}
```

Once polled, an async operation is pinned in place (`pin self` on `Operation.poll` and `pin slot` on `LocalExecutor.spawn_in`). Because the state machine cannot relocate after its first suspension, borrows of its own frame (locals, by-value parameters and loop views) remain valid across `await` and unwind in strict LIFO registration order on normal completion, error exit or cancellation:

```crux run expect-exit=42
module manual::frame_borrow;
import std::task;

async fn one(): i32 { return 1; }

async fn total(): i32 {
    var n = 41;
    let p = &mut n;
    let v = await one();
    *p = *p + v;
    return n;
}

fn main(): i32 { return task::block_on(total()); }
```

### Pinning (`pin self`, `E0211`) and guards (`E0923`)

Flow-based pinning prevents moving or overwriting storage once a `pin` borrow has anchored it. `Operation.poll(pin self: &mut Self, cx: &mut task::Cx)` pins every polled operation, and `LocalExecutor.spawn_in(pin slot: &mut Task<O>)` safely spawns stack-pinned task slots without `unsafe` (`Task.take()` retrieves the output once finished). Moving, reassigning or passing a pinned value to a non-`pin` `&mut` parameter fails with `E0211`:

```crux expect-error=E0211
module manual::pin_move;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn work(): i32 {
    discard await timer::sleep(Duration.from_nanos(0));
    return 42;
}

fn main(): i32 {
    var exec = LocalExecutor.new(2);
    var slot = Task.new(work());
    discard exec.spawn_in(&mut slot);
    let moved = move slot;
    discard move moved;
    return 0;
}
```

Types marked `@task::not_across_await` — including lock guards (`MutexGuard`, `RwLockReadGuard`, `RwLockWriteGuard`) and `MainThread` tokens — cannot stay live across an `await`, including when dropped implicitly after the suspension point (`E0923`). Drop or scope the guard before awaiting:

```crux expect-error=E0923
module manual::guard_across_await;
import std::sync::mutex::Mutex;
import std::task;

async fn one(): i32 { return 1; }

async fn bad(m: &Mutex<i32>): i32 {
    let g = m.lock();
    let v = await one();
    return *g.get() + v;
}

fn main() {}
```

### Structured children (`async let`, `Group`) and async cleanup (`defer await`)

Within an `async fn`, `async let name = expr;` spawns a child operation into an implicit local scope that can safely borrow disjoint locals from the enclosing frame, joining or cancelling-and-draining in LIFO order before leaving the block. Dynamic sets of borrowing children use `std::task::Group<ref O>` (`try_spawn(op: O): void fails O from op` returns `err(move op)` synchronously when full so callers recover the unspawned operation).

Inside an `async fn`, `defer await expr;` (or `defer discard await expr;`) registers asynchronous
cleanup that runs shielded under executor grace on completion, early return, `try` error, and
cooperative cancellation — such as flushing `AsyncTlsStream.close_notify()` before closing a
connection (nested `await` inside `defer`'s operand or multi-statement `defer { ... }` blocks are
rejected with `E0901`):

```crux run expect-exit=42
module manual::async_let_defer_await;
import std::task;

async fn bump(dst: &mut i32, delta: i32) {
    *dst = *dst + delta;
}

async fn run(out: &mut i32) {
    var local = 40;
    defer await bump(out, 2);
    async let work = bump(&mut local, 0);
    await work;
    *out = *out + local;
}

fn main(): i32 {
    var total = 0;
    task::block_on(run(&mut total));
    return total;
}
```

The caller can own the value and lend it to the operation. The loan then
remains valid across `await`.

```crux run expect-exit=42
module manual::caller_borrow;
import std::task;

async fn one(): i32 { return 1; }

async fn total(p: &mut i32): i32 {
    let v = await one();
    *p = *p + v;
    return *p;
}

fn main(): i32 {
    var n = 41;
    return task::block_on(total(&mut n));
}
```

## A frame-loop executor: `std::task::local`

`LocalExecutor` polls tasks that live in the caller's storage. Its entry table is allocated
once (`LocalExecutor.new(capacity)` or `.using(capacity, allocator)`); spawning, waking and
polling never allocate, so a frame loop that respawns into the same `Task` slots keeps a flat
allocation count. `run_until_stalled` polls each woken task once and returns how many it polled
(0: nothing ready, the frame moves on); `run` repeats it until no task is spawned.

```crux
module manual::local_executor;
import std::task;
import std::task::local::LocalExecutor;
import std::task::local::Task;

struct Yield impl task::Operation {
    left: u32;
}

type Yield.Output = u32;

fn Yield.poll(pin self: &mut Self, cx: &mut task::Cx): task::Poll<u32> {
    if (self.left == 0) {
        return task::Poll<u32>.ready { value: 1 };
    }
    self.left = self.left - 1;
    cx.waker().wake();
    return task::Poll<u32>.pending;
}

async fn frame_work(n: u32): u32 {
    let one = await Yield { left: 2 };
    return n + one;
}

fn main() {
    var executor = LocalExecutor.new(4);
    var slot = Task.new(frame_work(1));
    var total: u32 = 0;
    var frame: u32 = 0;
    while (frame < 10) {
        if (!slot.is_spawned()) {
            slot = Task.new(frame_work(frame));
            // SAFETY: neither `executor` nor `slot` moves while `slot` is spawned.
            unsafe {
                discard executor.spawn_slot(&mut slot);
            }
        }
        discard executor.run_until_stalled();
        if let n = slot.take() {
            total = total + n;
        }
        frame = frame + 1;
    }
}
```

`spawn_slot` is `unsafe`: neither the executor nor the slot may move while the task is spawned
(dropping either one first is fine; each unlinks the other). A waker names its entry and the
entry's generation, so a wake for a finished or dropped task is a no-op, even once a new task
holds the entry. A leaf wakes its waker before it returns `pending`, or the task is never polled
again; wakers must not outlive the executor.

For a fallible operation, bind the task and its executor to local variables.
Spawn the task directly, call that executor's `run()`, then take the output and
handle the result. An unsuccessful spawn can leave the output empty, so check
the optional even if the executor has finished. Taking before `run()` finishes
cannot discharge the obligation. Neither can polling until stalled. A pending
task can still produce a result later. If a call through an alias or a branch
leaves completion uncertain, the compiler keeps the obligation and reports
E0301 on an overwrite or unhandled exit.

An `async fn` may be generic (`async fn run<B: Backend>(dev: &B.Device)`), and interfaces may declare `async fn` requirements (with or without default `async fn` bodies). Each instance has its own operation type, and its body may await generic operations (`FenceWait<B>`), interface methods (`await self.step(d)`), or other generic `async fn`s.

```crux run expect-exit=42
module manual::async_interface;

import std::task;

interface Stepper {
    async fn step(self: &mut Self, delta: i32): i32;
    async fn double_step(self: &mut Self, delta: i32): i32 {
        let a = await self.step(delta);
        let b = await self.step(delta);
        return a + b;
    }
}

struct Counter impl Stepper {
    value: i32;
}

async fn Counter.step(self: &mut Self, delta: i32): i32 {
    self.value += delta;
    return self.value;
}

async fn run<H: Stepper>(h: &mut H, d: i32): i32 {
    return await h.double_step(d);
}

fn main(): i32 {
    var c = Counter { value: 12 };
    return task::block_on(run(&mut c, 6));
}
```

An async operation implements `task::Operation`. Include `import std::task;`
in the program. Omitting the module gives `E0901`.

```crux expect-error=E0901
module manual::without_task;

async fn answer(): i32 { return 42; }
fn main() {}
```

## Where an operation can suspend

The arms of an `if`, `if let` or `match` expression can await. Only the
selected arm suspends. A `match` whose arms await needs a place as its
input or a value that owns no resource. Use an explicit branch for a
conditional await and name intermediate results to preserve evaluation order.

```crux run expect-exit=42
module manual::await_branch;

import std::task;

async fn one(): i32 { return 1; }
fn first(): i32 { return 41; }

async fn answer(add: bool): i32 {
    let base = first();
    let extra = if add { await one() } else { 0 };
    return base + extra;
}

fn main(): i32 { return task::block_on(answer(true)); }
```

### Function signatures and recursion

**Not yet (E0901)** A `gen fn` cannot declare a type parameter.

```crux expect-error=E0901
module manual::generator_param;

import std::task;

gen fn values<T>(x: T): u32 { yield 1; }

fn main() {}
```

**Supported since L10.10:** `async fn main()` may be the entry point (returning `void`, `i32`, `u8`, `() fails E`, or `i32 fails E` without an explicit `import std::task;`).

```crux
module manual::async_entry;

async fn one(): i32 { return 1; }

async fn main(): void {
    discard await one();
}
```

**Not yet (E0901)** An `async fn` cannot return a borrow. Return an owned value.

```crux expect-error=E0901
module manual::return_loan;

import std::task;

async fn read(x: &i32): &i32 { return x; }

fn main() {}
```

**Not yet (E0901)** Unboxed self-recursive `async fn` calls (`await count(n - 1)`) have infinite frame size and are rejected; wrap the recursive call in `std::task::erased::boxed(...)` (re-exported as `std::task::scope::boxed`) to heap-erase it into a `BoxedOp<T>`.

```crux expect-error=E0901
module manual::recursive_await;

import std::task;

async fn count(n: i32): i32 {
    if (n == 0) { return 0; }
    return await count(n - 1);
}

fn main() {}
```

```crux run expect-exit=21
module manual::boxed_recursive_await;

import std::task;
import std::task::erased;

async fn sum_down(n: i32): i32 {
    if (n <= 0) { return 0; }
    return n + await erased::boxed(sum_down(n - 1));
}

fn main(): i32 {
    return task::block_on(sum_down(6));
}
```

### Expressions and statements

**Not yet (E0901)** The right operand of `&&` cannot contain an `await`.

```crux expect-error=E0901
module manual::and_await;

import std::task;

async fn one(): i32 { return 1; }

async fn test(b: bool): bool { return b && await one() == 1; }

fn main() {}
```

**Not yet (E0901)** The right operand of `||` cannot contain an `await`.

```crux expect-error=E0901
module manual::or_await;

import std::task;

async fn one(): i32 { return 1; }

async fn test(b: bool): bool { return b || await one() == 1; }

fn main() {}
```

**Not yet (E0901)** A match guard cannot suspend.

```crux expect-error=E0901
module manual::guard_await;

import std::task;

async fn one(): i32 { return 1; }

async fn guarded(x: i32): i32 {
    return match x { 1 if await one() == 1 => 42, _ => 0, };
}

fn main() {}
```

**Not yet (E0901)** A loop condition cannot suspend.

```crux expect-error=E0901
module manual::loop_await;

import std::task;

async fn one(): i32 { return 1; }

async fn poll(): i32 {
    while (await one() == 0) {}
    return 0;
}

fn main() {}
```

**Not yet (E0901)** A `defer` cannot contain an `await`.

```crux expect-error=E0901
module manual::defer_await;

import std::task;

async fn one(): i32 { return 1; }

fn log(n: i32) {}

async fn finish(): i32 {
    defer log(await one());
    return 0;
}

fn main() {}
```

**Not yet (E0901)** An `await` cannot follow a call in the same expression.

```crux expect-error=E0901
module manual::call_await;

import std::task;

async fn one(): i32 { return 1; }

fn first(): i32 { return 41; }

async fn answer(): i32 { return first() + await one(); }

fn main() {}
```

## Cancel and deadlines: `std::context`

One type carries cancellation and deadlines for every blocking std op. A `CancelSource` owns a
cancel scope; its `Context` (passed as `&Context`) is what work checks or waits on. Cancel is
one-shot. A deadline lives in the `Context` value, so `ctx.with_timeout(d)` narrows it without
allocating; `Context.none()` is never done and `Context.timeout(d)` has only a deadline.
`CancelSource.child_of(&ctx)` makes a scope that ends with its parent. Dropping a source cancels
it (Go's `defer cancel()`). `canceller()` hands the trigger to another thread.

```crux run expect-exit=0
module manual::context;

import std::context::CancelSource;
import std::context::Context;
import std::context::Reason;
import std::thread;
import std::time::Duration;

fn main(): i32 {
    let src = CancelSource.new();
    let ctx = src.context().with_timeout(Duration.from_secs(30));
    let job = CancelSource.child_of(&ctx);
    let job_ctx = job.context();
    let hook = job_ctx.on_done(fn(r: Reason) {
        // Runs once, on the cancelling thread.
    });
    let trigger = src.canceller();
    let t = thread::start(fn [move trigger](): bool {
        trigger.cancel();
        return true;
    });
    // `wait(timeout)` returns the reason, or null when `timeout` (here: none) ran out first.
    if ((job_ctx.wait(null) ?? Reason.deadline_exceeded) != Reason.cancelled) {
        return 1;
    }
    discard (move t).join();
    match job_ctx.check() {
        ok() => {
            return 2;
        },
        err(e) => {}, // io::ErrorKind.cancelled
    }
    let soon = Context.timeout(Duration.from_millis(1));
    if ((soon.wait(null) ?? Reason.cancelled) != Reason.deadline_exceeded) {
        return 3;
    }
    return 0;
}
```

`ctx.check()` fails with `io::ErrorKind.cancelled` or `.timed_out`. Use `ctx.reason()`
to distinguish the two. Calling `on_done(f)` returns a `DoneHook`. Dropping it
deregisters the callback and waits for a callback running on another thread to
finish. A callback can drop its own hook. Deadline expiry alone never runs hooks.

Use `ctx.done()` to await either cancellation or a deadline. It owns a handle on
the scope. Cancellation marks the task ready and interrupts the reactor wait,
including during `OsReactor.run_local` on another thread. Dropping the operation
cancels its pending timer and removes the cancellation hook.

`OsReactor` shares a timer heap across pending deadlines and `timer::sleep`
operations. These consume no OS wait handles. The Windows limit of 63 raw
`WaitHandle` registrations still applies to `OsReactor.register`. Without a
reactor, `timer::sleep` blocks the polling thread and `ctx.done()` needs a polling
executor such as `task::block_on` to notice deadline expiry.

Blocking `std::net` operations and `std::http` servers and clients (`Server.serve*`,
`App.serve*`, `h3::serve*`, `Client`, `H3Client`) take `&Context` directly so the same scope
drives shutdown and request cancellation.

Signals end a scope through `os::signal::cancel_on(signals, canceller)`: Ctrl-C (`interrupt`),
SIGTERM or a console close (`terminate`), SIGHUP (`hangup`, POSIX only) cancel it. A watcher
thread runs the cancel, never the signal handler. Dropping the returned `SignalCancel` puts back
what each signal did before. A Windows service's main fn gets a `&Context` the same way:
`os::windows::service::run_service` cancels it on an SCM stop, and `run_service_or_console` in
console mode on Ctrl-C / console close.

```crux run expect-exit=0
module manual::signal_cancel;

import std::context::CancelSource;
import std::os::signal;

fn main(): i32 {
    let src = CancelSource.new();
    let ctx = src.context();
    let signals: signal::Signal[2] = [.interrupt, .terminate];
    let hook = match signal::cancel_on(&signals, src.canceller()) {
        ok(h) => move h,
        err(e) => {
            return 1;
        },
    };
    // ... serve until `ctx` is done (Ctrl-C / SIGTERM) ...
    discard move hook; // the signals act as before again
    if (ctx.is_done()) {
        return 2;
    }
    return 0;
}
```

## Generators: `gen fn` and `yield`

A `gen fn` is the same state machine without a waker: calling it returns a
`std::iter::Iterator` whose `next()` runs the body to the next `yield v;` and returns `v`.
When the body ends, `next()` returns `null`, and keeps returning `null` if asked again, so a
`for` loop takes a generator directly. Locals live in the generator between yields; dropping a
half-consumed generator drops the ones still live.

```crux
module manual::generators;
import std::iter;

gen fn countdown(from: u32): u32 {
    var n = from;
    while (n > 0) {
        yield n;
        n = n - 1;
    }
}

fn main(): i32 {
    var total: u32 = 0;
    for (n in countdown(4)) {
        total = total + n;
    }
    var steps = countdown(2);
    discard steps.next();
    if (total != 10) {
        return 1;
    }
    return 0;
}
```

A `gen fn` names the type it yields (`gen fn f(): T`) and ends with a plain `return;` or by
falling off its body. `yield` is a statement only inside a `gen fn`; elsewhere it is an ordinary
name. Because `Iterator.next` takes `&mut self` rather than `pin self`, a generator's own frame
may move between `yield`s, so holding a borrow into a `gen fn`'s own frame across `yield` remains `E0209`. A `gen fn` cannot `await` (E0920): async generators come later.

```crux expect-error=E0209
module manual::gen_frame_borrow;
import std::iter;

gen fn bad(): i32 {
    var x = 1;
    let r = &x;
    yield 1;
    yield *r;
}

fn main() {}
```

## Counter-intuitive behavior and watch-outs

1. **Passing a `linear` value without a `drop fn` into an `async fn` fails `E0208` even with zero `await`s!**
   Why? The caller receives an unpolled `Operation` and may drop it *before the first poll* (`cancel-before-poll`).
   Because the body has not started yet, its parameters can only be released by a synchronous `drop fn`
   rollback. The same rule rejects holding an `ArrayList<Ticket>` across `await` when `Ticket` is
   linear without a `drop fn`, because the compiler cannot assume the list is empty at suspension:

```crux expect-error=E0208
module manual::async_linear_param_no_drop;

import std::task;

linear struct Ticket {
    id: u32;
}

fn Ticket.redeem(self: Ticket): u32 {
    return self.id;
}

async fn use_ticket(t: Ticket): u32 {
    return (move t).redeem();
}

fn main() {}
```

2. **Polling a completed operation panics at runtime (`P0012`).** Once `poll` returns `Poll.ready`,
   its frame state is finished and locals have been moved or dropped. Never poll an `Operation`
   again after `Poll.ready` (`LocalExecutor` and `task::join`/`select` fuse this automatically).

3. **Why `gen fn` still rejects frame borrows (`E0209`) while `async fn` allows them.**
   `Operation.poll` takes `pin self`, locking the async frame's address after the first poll, whereas
   `Iterator.next` takes an unpinned `&mut self`, so a `gen fn` iterator can be moved between
   `yield` calls. Thus `var x = 1; let r = &x; yield 1;` in a `gen fn` is `E0209`, while the exact
   same borrow across `await` in an `async fn` compiles and runs safely.

4. **Only `defer await expr;` (and `defer discard await expr;`) may suspend in `defer` (`E0901`).**
   Writing `defer log(await one());` or a multi-statement `defer { await one(); }` fails with
   `E0901`. Keep the cleanup helper as a single `async fn` call (`defer discard await stream.close_notify();`).

5. **Sequential `await`s do not run concurrently.** Writing `let a = await f(); let b = await g();`
   completes `f()` before even polling `g()`. Use `async let`, `task::join(a, b)`, `task::select(a, b)`,
   or `std::task::Group<ref O>` (`try_spawn`) to drive child operations concurrently.

6. **Partial moves in an `async fn` that suspends are rejected (`E0901`).** If an `async fn` body
   contains any `await`, moving a single field out of a local struct (`let x = move s.field;`) fails
   with `E0901`; destructure the whole struct (`let S { field, .. } = move s;`) or move fields in a
   synchronous helper instead.

7. **Windows `WaitHandle` 63-object limit vs. unlimited sockets and timers.** `OsReactor` uses
   `std::task::poll::Poller` (IOCP + `\Device\Afd` on Windows, `epoll` on Linux) for sockets with no
   63-handle ceiling, and a shared user-space timer heap for `timer::sleep` and deadlines (zero OS
   handles per timer). Only raw `os::WaitHandle` registrations share Windows' 63-handle limit.

8. **Two cancellation systems bridge cleanly via `task::scope::from_context`.** `std::task::Scope` /
   `CancelScope` (`cx.scope()` / `task::timeout` / `task::shield`) is core/no-OS, while
   `std::context::Context` / `CancelSource` drives blocking OS I/O (`std::net`, `std::http`) and OS
   signals. Use `std::task::scope::from_context(&ctx)` when passing a `std::context::Context` into
   `task::block_on_ctx` or `Task.with_scope`.
