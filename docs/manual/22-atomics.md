# Atomics and statics: `std::atomic`, `static`

`Atomic<T>` is a value several threads may read and write at once without a lock. Each operation
is one hardware atomic instruction; the compiler provides them (there is no Agni body to step
into), and the memory model is C11 / C++20's as LLVM implements it (spec section 12 Atomics, memory
model and statics). `Atomic<T>` is `Share` and `Transfer` ([chapter 15](15-interior-mutability.md)),
so a `&Atomic<T>` may cross threads: [chapter 23](23-threads.md) starts them, and its locks and
channels are built from these operations. `std::atomic` imports nothing from the OS and never
allocates: a signal handler may use it. A program-wide atomic is a `static` (below).

## Mental model: why plain reads and writes break across threads

Beginners often assume that reading or writing an integer in memory is always "instant". On modern
hardware and optimizing compilers, **two things break** when two threads touch a plain variable without
synchronization:

1. **Compiler transformations.** The compiler may keep a variable in a CPU register across a loop,
   merge two writes, or reorder independent loads and stores.
2. **CPU store buffers and out-of-order cores.** Each core buffers stores in a local store queue
   before they reach shared cache. Thread A writing `data = 7; ready = true;` can become visible to
   Thread B in the reverse order (`ready == true`, `data == 0`) even on x86/ARM hardware without
   synchronization!

`Atomic<T>` solves both problems for a single machine word (`bool`, 8–64-bit integer, or pointer):

- **Atomicity (no torn values):** every load, store, or read-modify-write (`swap`, `compare_exchange`,
  `fetch_add_wrapping`) sees one complete value, never half of an old value mixed with half of a new one.
- **Memory ordering (`MemoryOrder`):** controls how writes *before* an atomic store become visible to a
  thread that performs a matching atomic load:
  - `.relaxed`: atomic and coherent on that single variable, **zero** cross-variable ordering guarantees.
    Great for independent statistics counters.
  - `.release` (on stores / RMWs) + `.acquire` (on loads / RMWs): **one-way publication**. Every
    memory write made before `ready.store_explicit(true, .release)` is guaranteed visible after
    `ready.load_explicit(.acquire)` reads `true`.
  - `.acq_rel`: both `.acquire` and `.release` on a single read-modify-write (`compare_exchange`,
    `fetch_add_wrapping`, `swap`).
  - `.seq_cst` (the default on `load()`, `store()`, etc.): `.acq_rel` plus a **single global order**
    agreed upon by every thread (needed for multi-variable patterns like Dekker/store-buffering).

```text
Thread A (Producer)                      Thread B (Consumer)
───────────────────                      ───────────────────
data.store_explicit(7, .relaxed)
   │  (cannot sink below release)
   ▼
ready.store_explicit(true, .release) ──▶ ready.load_explicit(.acquire) == true
                                            │  (cannot hoist above acquire)
                                            ▼
                                         data.load_explicit(.relaxed) == 7
```

## Why this design

- **Default `seq_cst`, opt-in `_explicit`.** Newcomers get safe sequential consistency by writing
  `flag.load()` and `flag.store(true)` without studying hardware memory models first. Systems
  authors needing ARM64 `LDAPR`/`STLR` or relaxed counters opt into `_explicit` with zero overhead.
- **Compile-time constant `MemoryOrder` (`E0861`) and no `consume`.** Requiring the order to be a
  literal/constant variant at the call site lets LLVM emit the exact CPU barrier with no runtime
  `switch` branch. `memory_order_consume` from C11/C++11 is omitted because every major compiler
  quietly promotes it to `acquire`.
- **Only lock-free widths (`E0860`).** C++ `std::atomic<BigStruct>` compiles by silently wrapping a
  hidden global mutex (`is_lock_free() == false`), which deadlocks in signal handlers and breaks ABI
  expectations. Agni rejects non-lock-free `Atomic<T>` at compile time (`E0860`), so
  `is_lock_free()` is unconditionally `true` and `Atomic<T>` matches C `_Atomic T` byte for byte.
- **Explicit `_wrapping` arithmetic.** Hardware `LOCK XADD` wraps silently on overflow; naming it
  `fetch_add_wrapping` / `fetch_sub_wrapping` preserves Agni's rule that integer wraparound is always
  explicit.
- **Constant `static` initialization (`E0862`).** `static` variables hold constant expressions only
  (no pre-`main` constructors, eliminating C++'s static initialization order fiasco) and require
  `Share` so shared globals are data-race-free by type.

## Coming from C / C++ / Rust

| Concept | C11 (`<stdatomic.h>`) | C++ (`std::atomic<T>`) | Rust (`std::sync::atomic`) | Agni (`std::atomic::Atomic<T>`) |
|---|---|---|---|---|
| Type spelling | `_Atomic uint32_t` | `std::atomic<uint32_t>` | `AtomicU32` / `AtomicPtr<T>` | `Atomic<u32>` / `Atomic<T*>` / `Atomic<T*?>` |
| Non-lock-free `T` | allowed (hidden lock) | allowed (hidden lock) | does not exist | rejected at compile time (`E0860`) |
| Default ordering | `seq_cst` | `seq_cst` | explicit on every call | `seq_cst` (plain) or `_explicit` |
| Order parameter | `memory_order` (can be runtime) | `std::memory_order` | `Ordering` (const/optimized) | compile-time `MemoryOrder` literal (`E0861`) |
| `consume` order | `memory_order_consume` | `memory_order_consume` | none | none |
| Fetch-add overflow | wraps (unsigned) / UB (signed) | wraps (2's complement) | `fetch_add` wraps | `fetch_add_wrapping` (explicitly wrapping) |
| Exclusive `&mut` bypass | none | none | `get_mut(&mut self)` | `get_mut(self: &mut Self): &mut T` |
| Globals | global `_Atomic` / UB if non-atomic | `inline`/`static` + dynamic init | `static` (`Sync`, `const` init) | `static` (`Share`, `const` init, `E0862`) |

## Operations

`T` is `bool`, `u8`-`u64`, `i8`-`i64`, `usize`, `isize` or a raw pointer. The layout is `T`'s, with
alignment equal to the size: the same bytes as C `_Atomic T`. Every operation takes `&self`:

| Operation | Result | `T` |
| --- | --- | --- |
| `load()` | the value | all |
| `store(v)` | none | all |
| `swap(v)` | the old value | all |
| `compare_exchange(expected, desired)` | `T fails T`: `ok(old)` when it stored, `err(current)` when not | all |
| `compare_exchange_weak(expected, desired)` | same; may fail spuriously (use it in a retry loop) | all |
| `fetch_add_wrapping(v)`, `fetch_sub_wrapping(v)` | the old value; wraps on overflow | integers |
| `fetch_and(v)`, `fetch_or(v)`, `fetch_xor(v)` | the old value | integers, `bool` |
| `fetch_nand(v)`, `fetch_min(v)`, `fetch_max(v)` | the old value | integers |

`Atomic<T>.new(v)` makes one, `into_inner()` unwraps it, `as_ptr()` gives the address for C (access
through it is `unsafe` and must stay atomic). Arithmetic says `wrapping` because the hardware wraps,
and Agni never wraps silently elsewhere.

```agni run expect-exit=42
module manual::atomics;

import std::atomic::Atomic;

struct Stats {
    hits: Atomic<u32>;
}

fn record(stats: &Stats): u32 {
    return stats.hits.fetch_add_wrapping(1);
}

fn main(): i32 {
    let stats = Stats { hits: Atomic<u32>::new(40) };
    record(&stats);
    record(&stats);
    let flag = Atomic<bool>::new(false);
    flag.store(true);
    match stats.hits.compare_exchange(42, 0) {
        ok(old) => { return old as i32; }
        err(current) => { return 1; }
    }
}
```

## Orderings: the `_explicit` forms

The plain forms are sequentially consistent (`seq_cst`). Each operation also has an `_explicit`
form that takes `std::atomic::MemoryOrder` values after its other arguments: `.relaxed`,
`.acquire`, `.release`, `.acq_rel`, `.seq_cst` (no `consume`). `compare_exchange_explicit` takes two:
the order when it stores and the order of the load when it fails.

```agni run expect-exit=7
module manual::orders;

import std::atomic;
import std::atomic::Atomic;

fn main(): i32 {
    let ready = Atomic<bool>::new(false);
    let data = Atomic<i32>::new(0);
    data.store_explicit(7, .relaxed);
    ready.store_explicit(true, .release); // publishes the relaxed store above
    if (ready.load_explicit(.acquire)) {  // pairs with the release store
        return data.load_explicit(.relaxed);
    }
    atomic::fence(.seq_cst);
    return 0;
}
```

An order is written at the call, as a `MemoryOrder` case; anything else is E0861, and so is an
order the operation cannot have:

| Operation | Invalid orders |
| --- | --- |
| `load_explicit` | `.release`, `.acq_rel` (a load cannot release) |
| `store_explicit` | `.acquire`, `.acq_rel` (a store cannot acquire) |
| `compare_exchange*_explicit` failure order | `.release`, `.acq_rel` (a failed exchange only loads) |
| `fence`, `compiler_fence` | `.relaxed` (orders nothing) |

```agni expect-error=E0861
module manual::bad_order;

import std::atomic::Atomic;

fn peek(a: &Atomic<u32>): u32 {
    return a.load_explicit(.release);
}
```

## Exclusive access: `get_mut`

With a `&mut Atomic<T>` no other thread can see the atomic, so `get_mut()` hands out a plain
`&mut T` (no atomic instruction). `is_lock_free()` is always `true`: an `Atomic<T>` that would need
a lock is rejected where it is written ([Widths](#widths-e0860) below).

```agni run expect-exit=42
module manual::atomic_get_mut;

import std::atomic::Atomic;

fn main(): u32 {
    var counter = Atomic<u32>::new(40);
    let value = counter.get_mut();
    *value = *value + 2;
    if (!counter.is_lock_free()) {
        return 1;
    }
    return counter.load();
}
```

## Fences

`atomic::fence(order)` orders the thread's relaxed accesses around it (a release fence before a
relaxed store pairs with an acquire fence after a relaxed load that reads it).
`atomic::compiler_fence(order)` emits no instruction: it only stops the compiler from moving memory
accesses across it, which is what a signal handler and the code it interrupts need (both run on one
thread). Both can be imported by name and called bare:

```agni run expect-exit=3
module manual::fences;

import std::atomic::Atomic;
import std::atomic::fence;

fn main(): i32 {
    let data = Atomic<i32>::new(0);
    data.store_explicit(3, .relaxed);
    fence(.release); // orders the relaxed store before any later flag store
    return data.load_explicit(.relaxed);
}
```

## Widths: E0860

Only lock-free atomics exist. A `T` outside the list above is E0860, and so is a 128-bit integer on
x86-64 today: it needs the `cx16` instruction, which the default CPU baseline does not assume yet.
The message names the target and the missing feature.

```agni expect-error=E0860 arch=x86_64
module manual::wide;

import std::atomic::Atomic;

fn read(a: &Atomic<u128>): u128 {
    return a.load();
}
```

Pointer atomics have `load`, `store`, `swap` and `compare_exchange` only (no pointer arithmetic);
`bool` has no arithmetic, `nand`, `min` or `max` (E0102). An optional pointer `T*?` is one word
(`null` is the null pointer), so `Atomic<T*?>` works the same way and matches C `_Atomic(T *)`:

```agni run expect-exit=0
module atomics::optional_pointer;
import std::atomic::Atomic;

static HEAD: Atomic<i32*?> = Atomic::new(null);

fn main(): i32 {
    var x: i32 = 7;
    if (HEAD.load() != null) { return 1; }
    HEAD.store(&raw mut x);
    if let p = HEAD.swap(null) {
        unsafe { return p.read() - 7; }
    }
    return 2;
}
```

## Statics: `static`

`static NAME: T = value;` is one object for the whole program, shared by every thread. Its
initializer is a constant (a literal, a `const`, `Atomic.new(c)`, the std lock constructors, a
struct or array literal of constant parts): the value is in the program's data from the start, and
nothing runs before `main` or after it. `@layout::align(N)` raises its alignment, for example to give
a hot counter its own cache line.

```agni run expect-exit=42
module manual::statics;

import std::atomic::Atomic;
import std::thread;

static HITS: Atomic<u64> = Atomic::new(0);
@layout::align(64) // its own cache line: no false sharing with HITS
static FAST: Atomic<u64> = Atomic::new(0);
static LIMIT: u64 = 1000;

fn count() {
    var i: u64 = 0;
    while (i < LIMIT) {
        HITS.fetch_add_wrapping(1);
        FAST.fetch_add_wrapping(2);
        i += 1;
    }
}

fn main(): i32 {
    thread::scope(fn(s: &thread::Scope) {
        let a = s.start(fn(): u32 { count(); return 0; });
        let b = s.start(fn(): u32 { count(); return 0; });
    });
    if (HITS.load() != 2000 || FAST.load() != 4000) {
        return 1;
    }
    return 42;
}
```

Every thread may reach a static, so its type must be `Share` (E0862): an `Atomic`, a `Mutex`, plain
data that never changes. A `Cell` is not:

```agni expect-error=E0862
module manual::static_cell;

import std::cell::Cell;

static COUNT: Cell<u32> = Cell.new(0);
```

A static is never assigned (E0862 again); it changes only through its type's own API, so every
write is an atomic operation or happens under a lock:

```agni expect-error=E0862
module manual::static_assign;

static LIMIT: u32 = 10;

fn raise() {
    LIMIT = 20;
}
```

Per-thread globals (`thread_local static`), lock statics and `MainThread` are in
[chapter 23](23-threads.md) (Globals).

## Sharing an atomic with C

`Atomic<T>` has the layout of C `_Atomic T` (the size of `T`, aligned to its size) and the same
instructions, so C and Agni may work on one object at once: hand C the address from `as_ptr()`, and
C declares the parameter `_Atomic uint32_t *` (spec section 14, Foreign storage: C atomics are
`Atomic<T>`). The `c-atomic-twins` test runs exactly this against clang-compiled C.

```agni
module manual::atomic_c;

import std::atomic::Atomic;

// C: uint32_t c_bump(_Atomic uint32_t *p) { return atomic_fetch_add(p, 1); }
extern C fn c_bump(p: u32*): u32;

static TICKS: Atomic<u32> = Atomic::new(0);

fn tick(): u32 {
    // SAFETY: TICKS lives for the whole program; C touches it only through atomics.
    unsafe {
        return c_bump(TICKS.as_ptr());
    }
}
```

When a record has an `_Atomic` field or a function takes a pointer to an
`_Atomic` value, `agni bind-c` reports the declaration as “not bound”.
Declare those bindings by hand as above. The `idiom_cases` test in
`tests/bind_c/test_bind_c.py` checks both cases against a C header.

## Tested on real threads

The `litmus` test runs the classic shapes on real threads, a million rounds each, through a C
thread driver and again on Agni threads (under ThreadSanitizer on Linux): message passing
(release / acquire), store buffering (`seq_cst`), load buffering (release / acquire), read-read
coherence (relaxed) and IRIW (`seq_cst`, four threads). The forbidden outcome never appears; store
buffering with release / acquire, which is allowed to show both loads `0`, must show it at least
once, so a harness that sees no reordering fails instead of passing.

## Counter-intuitive behavior and watch-outs

1. **`MemoryOrder` cannot come from a variable or function parameter (`E0861`).** The compiler
   requires a `MemoryOrder` variant directly at the `_explicit` call site; wrapping `load_explicit`
   in a helper that takes `order: MemoryOrder` is rejected:

```agni expect-error=E0861
module manual::dynamic_order;

import std::atomic::Atomic;
import std::atomic::MemoryOrder;

fn load_with(a: &Atomic<u32>, order: MemoryOrder): u32 {
    return a.load_explicit(order);
}

fn main() {}
```

2. **`Atomic<f32>` / `Atomic<f64>` and baseline x86-64 `Atomic<u128>` are `E0860`.** Only `bool`,
   8–64-bit integers, `usize`, `isize`, raw pointers (`T*`), and optional raw pointers (`T*?`) are
   lock-free on baseline targets. For atomic floats, store `u32` / `u64` and convert with
   `memory::bitcast` (`std::memory`). Note also that `Atomic<T*>` has **no** `fetch_add_wrapping`
   (`E0102`) — only `load`, `store`, `swap`, and `compare_exchange*`.

3. **`compare_exchange_weak` can fail spuriously, and CAS does not prevent ABA.** On LL/SC CPUs
   (like ARM64 without LSE), `compare_exchange_weak` can return `err(current)` even when `current ==
   expected` (for example due to an interrupt or cache line eviction). Use `compare_exchange_weak`
   inside retry loops, and `compare_exchange` for one-shot transitions. In lock-free data
   structures using `Atomic<T*?>`, reusing a freed node at the same address can fool a pointer CAS
   (the **ABA problem**); pack a monotonic generation tag or protect reclamation with a lock/epoch.

4. **CAS failure order cannot be stronger than its success order or be `.release` / `.acq_rel` (`E0861`).**
   When `compare_exchange_explicit` fails, it only reads the current value; passing `.release` or
   `.acq_rel` as the fifth argument is rejected at compile time.

5. **False sharing silently destroys multi-core scaling.** Two `Atomic<u64>` statics or struct
   fields placed side-by-side usually land in the same 64-byte CPU cache line. When two cores hammer
   different counters in the same cache line, the hardware bounces cache ownership back and forth on
   every write. Separate hot per-thread or contested atomics with `@layout::align(64)`.

6. **Never mix atomic and plain accesses through `as_ptr()`.** Calling `a.as_ptr()` is safe, but
   reading or writing that pointer with non-atomic C/Agni dereferences while another thread may
   touch `a` is a data race (UB). Use `a.get_mut()` when you hold an exclusive `&mut Atomic<T>` —
   borrow checking proves no other thread can observe it.

7. **`agni bind-c` leaves C `_Atomic` declarations unbound.** If a C header has a struct field or
   parameter using `_Atomic`, `agni bind-c` skips it; write the `extern C fn` declaration manually
   with `u32*` / `Atomic<u32>` as shown in [Sharing an atomic with C](#sharing-an-atomic-with-c).
