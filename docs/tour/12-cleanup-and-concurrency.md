# 12. Cleanup and Concurrency

In our final tour stop, we look at two superpowers that make Agni shine for real-world software:
**deterministic cleanup** (even for steps you must never forget) and **safe concurrency** (threads
and async tasks with data races caught at compile time).

## Cleanup: `defer`, `drop fn`, and `linear`

Agni cleans up in **reverse order** at the end of every `{ ... }` block — whether you leave by
falling off the end, `return`, `break`, `continue`, or a propagating `try` error.

Three tools cover every cleanup job:

| Tool | Use it when... |
|---|---|
| **`defer`** | You want a one-off action to run when the current `{ ... }` block exits |
| **`drop fn`** | A struct owns a resource (memory, socket, file) that should clean up automatically |
| **`linear struct`** | Forgetting to call a finishing step (like `commit` or `finish`) would be a bug |

### Lazy `defer`

`defer` runs at **block exit**, so you can register cleanup right after opening a resource and keep
using it freely in the same block:

```agni run expect-output
module tour::defer_demo;

import std::io;

fn main() fails io::IoError {
    {
        defer discard io::println("cleanup 1 (runs last)");
        defer discard io::println("cleanup 2 (runs first)");
        try io::println("doing work");
    }
    try io::println("after block");
    return ok();
}
```

```output
doing work
cleanup 2 (runs first)
cleanup 1 (runs last)
after block
```

### Automatic destructors: `drop fn`

Write `drop fn Type(self: &mut Type)` to attach automatic cleanup directly to a struct:

```agni run expect-output
module tour::drop_demo;

import std::io;

struct Guard {
    id: i32;
}

drop fn Guard(self: &mut Guard) {
    discard io::println($"dropping guard {self.id}");
}

fn main() fails io::IoError {
    {
        let g = Guard { id: 1 };
        try io::println($"using guard {g.id}");
    }
    try io::println("done");
    return ok();
}
```

```output
using guard 1
dropping guard 1
done
```

### Must-consume values: `linear struct`

Destructors are great for silently releasing resources, but they cannot return an error (like a
failed flush or database commit). Declare a **`linear struct`** when the compiler must **force**
callers to consume the value explicitly on every normal path:

```agni run expect-output
module tour::linear_demo;

import std::io;

linear struct Ticket {
    code: i32;
}

fn redeem(t: Ticket): i32 {
    let Ticket { code } = move t;
    return code;
}

fn main() fails io::IoError {
    let t = Ticket { code: 42 };
    let value = redeem(move t);
    try io::println($"redeemed={value}");
    return ok();
}
```

```output
redeemed=42
```

If you forget to call `redeem(move t)`, Agni refuses to compile (`E0208`)!

```agni expect-error=E0208
module tour::linear_forgotten;

linear struct Ticket {
    code: i32;
}

fn main() {
    let t = Ticket { code: 7 };
}
```

## Threads with `std::thread`

To run work in parallel on multiple CPU cores, use **`std::thread::start`**. Pass owned values in
with `[move x]` — the compiler checks that everything crossing threads is safe (`Transfer`), so
data races are rejected before your program ever runs.

```agni run expect-output
module tour::threads_demo;

import std::io;
import std::thread;

fn main() fails io::IoError {
    let a: i32 = 20;
    let b: i32 = 22;
    let worker = thread::start(fn [move a, move b](): i32 {
        return a + b;
    });
    let answer = (move worker).join();
    try io::println($"thread returned {answer}");
    return ok();
}
```

```output
thread returned 42
```

When threads only need to *borrow* local data until they finish, `thread::scope` guarantees every
spawned thread ends before the scope returns — letting them borrow stack variables safely!

## Async functions: `async fn` and `await`

OS threads are great for CPU-heavy work. When you want thousands of lightweight I/O tasks waiting
concurrently without giving each one its own 2 MiB thread stack, write **`async fn`**.

Calling an `async fn` does **zero work** until an executor polls it (such as `std::task::block_on`),
and compiles straight into a compact state machine with no hidden heap allocation:

```agni run expect-output
module tour::async_demo;

import std::io;
import std::task;

async fn double(x: i32): i32 {
    return x * 2;
}

async fn compute(): i32 {
    let a = await double(10);
    let b = await double(11);
    return a + b;
}

fn main() fails io::IoError {
    let result = task::block_on(compute());
    try io::println($"async result={result}");
    return ok();
}
```

```output
async result=42
```

## Where to go next

Congratulations — you've finished the Agni Language Tour! You now know the core mental model behind
every Agni program: explicit types, checked math, `enum`/`T?`/`fails`, single-owner memory, `from`
borrows, collections, generics, cleanup, threads, and async.

Here are the best places to continue in the **Technical Manual**:

- [Manual Overview](../manual/README.md) — browse every chapter in order.
- [Ch. 7: Cleanup (`defer`, `drop fn`, `linear`)](../manual/07-cleanup.md)
- [Ch. 13: Reading diagnostics](../manual/13-diagnostics.md) — every `E0xxx` and `P000x` code.
- [Ch. 14: Unsafe and raw memory](../manual/14-unsafe-raw-memory.md) — allocators and pointers.
- [Ch. 17: C interop](../manual/17-c-interop.md) — calling C libraries cleanly.
- [Ch. 21: OS and files (`std::fs`, `std::env`, `std::path`)](../manual/21-os-files.md)
- [Ch. 23: Threads (`std::thread`, `Mutex`, channels)](../manual/23-threads.md)
- [Ch. 26: Async (`std::task`, reactors, `pin`)](../manual/26-async.md)
- [Agni for Agents & Systems Programmers](../agents/agni-for-agents.md) — handy syntax cheat sheet.
- [Standard Library Index](../std-index.md) — every public `std` symbol.

## Key takeaways

- `defer` runs lazily at block exit in reverse order; `drop fn` automates resource cleanup on structs.
- `linear struct` turns "forgot to finish/commit" into a compile error (`E0208`).
- `std::thread::start` + `[move ...]` + `.join()` runs parallel CPU work safely.
- `async fn` + `await` + `task::block_on` gives lightweight, zero-hidden-allocation concurrency.

## Try it

1. Add a third `defer` inside a nested `{ ... }` block and predict the exact print order.
2. Spawn two threads with `thread::start`, compute half a sum in each, and add their `.join()` results.
3. Add a third `await` step to `compute()` in the async example and run it with `task::block_on`.
