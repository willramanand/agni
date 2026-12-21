# Interior mutability

A shared `&T` normally promises "nobody writes this while the borrow lives." Some state needs to change behind shared borrows anyway: a counter bumped from several places, a cached value, a dirty flag, or a synchronized lock. Agni has **one** primitive that allows writes through `&`: `std::memory::InteriorMut<T>`. Every safe type that mutates through `&`—including `Cell`, `Atomic`, `Mutex`, `RwLock`, `Once`, and `MainThread`—is built on it, giving the optimizer and concurrency checker one unified rule to track.

## Mental Model

Think of interior mutability as **moving exclusivity from compile time to a specific protocol**:

- **Why ordinary `&T` forbids mutation:** For ordinary types, the compiler marks `&T` as `readonly` and `noalias` to the optimizer. Casting `&raw x` to `T*` and writing behind `&T` on a plain struct violates those guarantees (undefined behavior).
- **What `InteriorMut<T>` changes:** Any type containing `InteriorMut<T>` (directly in a field, enum payload, array, optional, result, or generic argument) suppresses `readonly`/`noalias` promises and places static instances in writable `.data`/`.bss` instead of `.rodata`.
- **Single-thread vs. cross-thread (`Share` vs. `Transfer`):**
  - `InteriorMut<T>` and `Cell<T>` are **not `Share`** (two threads must never read/write the same `Cell` via `&Cell<T>` at once), **but they ARE `Transfer` when `T: Transfer`**—you can safely move sole ownership of a `Cell<i32>` to another thread!
  - `Atomic<T>`, `Mutex<T>`, `RwLock<T>`, and `Once<T>` wrap `InteriorMut<T>` with hardware atomic instructions or OS futex locks and explicitly declare `impl unsafe Share` so multiple threads can safely hold `&` references to them.
- **Graphs and cross-links:** Before reaching for `Shared<Cell<T>>`, prefer `std::collection::store::Store<T>` + `Handle<T>` (generation-checked keys with ordinary `&` / `&mut` borrowing) so cycles cannot leak memory.

## Why This Design

- **Why `InteriorMut<T>` instead of C++ `mutable` fields:** C++ `mutable` lets any field mutate through `const&` with zero thread-safety tracking—mutating a `mutable` cache field across two threads is silent data-race UB. In Agni, interior mutability automatically strips `Share`, forcing synchronization (`Mutex` / `Atomic`) before threads can share `&`.
- **Why `Cell<T>` (copy/swap) instead of `Mutex<T>` for single-threaded code:** `Mutex<T>` pays atomic/lock overhead and returns a `MutexGuard` that cannot cross `await` (`E0923`). `Cell<T>` has **zero runtime flags and zero lock overhead** because it never hands out a `&T` or `&mut T` to its interior—it only copies (`get`), overwrites (`set`), exchanges (`replace` / `swap`), or unwraps (`into_inner`).
- **Why `impl not Share` / `impl not Transfer`:** Instead of poisoning types with dummy raw-pointer fields, types that must remain confined to one thread or one owner declare `impl not Share` or `impl not Transfer` directly without needing `unsafe`.

## Coming from C, C++, and Rust

| Concept | C | C++ | Rust | Agni |
|---|---|---|---|---|
| Mutate behind shared ref | Cast away `const` (UB if object `const`) | `mutable` member (no thread check) | `UnsafeCell<T>` | `std::memory::InteriorMut<T>` |
| Zero-flag copy/swap cell | N/A | `mutable T` (unchecked) | `std::cell::Cell<T>` | `std::cell::Cell<T>` (`!Share`, `Transfer` if `T: Transfer`) |
| Shared lock | `pthread_mutex_t` (manual) | `std::mutex` (separate from data) | `Mutex<T>` (`Send` + `Sync`) | `std::sync::Mutex<T>` (wraps `InteriorMut<T>`, no poisoning) |
| Thread-safety properties | None | None | `Sync` / `Send` traits | `Share` / `Transfer` structural properties + `impl unsafe` / `impl not` |
| Graphs / cyclic links | Raw pointers | Raw pointers / `weak_ptr` | `Rc<RefCell<T>>` or slot arena | `Store<T>` + `Handle<T>` (first choice) or `Shared<Cell<T>>` + `Weak<T>` |

## Which one to use

| Type | Use it for | Threads | Cost |
|---|---|---|---|
| `memory::InteriorMut<T>` | building a new safe wrapper (unsafe building block) | one | none |
| `cell::Cell<T>` | small values copied in and out (`get` / `set`), or swapped whole (`replace` / `swap`) | one | none, no flag |
| `Atomic<T>` | a counter or flag shared across threads | many | atomic operations |
| `Mutex<T>` | a larger value shared across threads | many | lock |
| `Once<T>` | lazy one-time init | many | one check |
| `MainThread<T>` | state only the main thread may touch | main only | re-entry flag |
| `Shared<T>` / `Weak<T>` | reference-counted ownership | one | reference count |
| `Store<T>` / `Handle` | graphs and cross-links; reach for these first | one | index check |

`Cell` cannot be shared across threads (see [`Share` and `Transfer`](#share-and-transfer)
below). See [atomics](22-atomics.md) for shared counters and [threads](23-threads.md)
for locks, one-time initialization and main-thread state.

## `Cell<T>`

`cell::Cell<T>` never hands out a reference to its contents, so no runtime flag is needed:

- `Cell.new(v)` wraps a value; `into_inner()` unwraps it.
- `get()` returns a copy; `T` must be Copy (E0102 otherwise).
- `set(v)` stores a value and drops the old one; `replace(v)` stores and returns the old one.
- `swap(&other)` exchanges two cells (the same cell twice is fine).

Two `&Cell` of one cell may be live at once; a write through one is seen through the other.

```agni run expect-exit=42
module interior::counter;

import std::cell::Cell;

struct Stats {
    hits: Cell<i32>;
    misses: Cell<i32>;
}

fn record(stats: &Stats, hit: bool) {
    if (hit) {
        stats.hits.set(stats.hits.get() + 1);
    } else {
        stats.misses.set(stats.misses.get() + 1);
    }
}

fn add_both(a: &Cell<i32>, b: &Cell<i32>) {
    a.set(a.get() + 10);
    b.set(b.get() + 20);
}

fn main(): i32 {
    let stats = Stats { hits: Cell::new(0), misses: Cell::new(0) };
    record(&stats, true);
    record(&stats, true);
    record(&stats, false);
    add_both(&stats.hits, &stats.hits);
    let old = stats.misses.replace(10);
    return stats.hits.get() + stats.misses.get() + old - 1;
}
```

`get` copies out, so a non-Copy payload uses `replace` / `swap` / `into_inner` instead:

```agni expect-error=E0102
module interior::not_copy;

import std::cell::Cell;

struct Name {
    id: i32;
}

drop fn Name(self: &mut Name) {}

fn main() {
    let c = Cell::new(Name { id: 1 });
    let n = c.get();
}
```

A `&mut` of a cell is still exclusive: no `&` of it while the `&mut` lives (E0202).

## `InteriorMut<T>`

`memory::InteriorMut<T>` is the raw building block. `get_ptr()` gives a writable `T*` from a shared
`&`; getting it is safe, reading or writing through it needs `unsafe { }`, and the wrapper's author
promises no other live `&` / `&mut` into the contents during the access (D-C126). The compiler never
gives a value that holds an `InteriorMut` (directly, in a field, an array element or a generic
argument) LLVM `noalias` / `readonly` promises, so the write is defined.

```agni run expect-exit=7
module interior::raw;

import std::memory::InteriorMut;

fn poke(slot: &InteriorMut<i32>) {
    unsafe {
        *slot.get_ptr() = 7;
    }
}

fn main(): i32 {
    let slot = InteriorMut<i32>::new(0);
    poke(&slot);
    return (move slot).into_inner();
}
```

## `Share` and `Transfer`

Two properties say what may cross threads (spec section 12, rule 7). `Share`: a `&T` may be used from
several threads at once. `Transfer`: a value may move to another thread. Nobody writes them; the
compiler reads them off the type's parts:

| type | `Share` | `Transfer` |
| --- | --- | --- |
| integers, floats, `bool`, `char`, fn pointers, enums without payloads | yes | yes |
| raw pointers (`T*`, `const T*`, `T*?`), `Shared<T>` | no | no |
| `InteriorMut<T>`, `Cell<T>` | no | if `T: Transfer` |
| `MainThread<T>` | yes (unchecked off-main panics) | no (`impl not Transfer`) |
| `&T` | if `T: Share` | if `T: Share` |
| `&mut T` | if `T: Share` | if `T: Transfer` |
| `own T`, arrays, views, `T?`, results, struct fields, enum payloads, closures (their captures) | if every part has it | if every part has it |
| interface references, `own` interface values | no | no |

Private fields count too. A generic instance is checked with its arguments filled in, so
`Wrap<Cell<i32>>` is not `Share` while `Wrap<i32>` is. Generic code asks for the property with a bound;
inside the body a type parameter has it only when it carries the bound:

```agni run expect-exit=0
module interior::markers;

fn needs_share<T: Share>(value: &T) {}

struct Point {
    x: i32;
    y: i32;
}

fn forward<T: Share>(value: &T) {
    needs_share(value);
}

fn main(): i32 {
    let p = Point { x: 1, y: 2 };
    needs_share(&p);
    forward(&p);
    return 0;
}
```

A type whose parts fail the rule but which is still safe to share (a pointer only ever read, a count
kept by atomics) opts in with `impl unsafe Share` / `impl unsafe Transfer` on its declaration, and a
`///` comment directly above it states the invariant that makes it safe. Without that comment the
conformance is E0863; so is the safe spelling `impl Share`, and a bound the type does not meet. Conversely,
a type whose fields *do* satisfy `Share` or `Transfer` can opt out safely with `impl not Share` or
`impl not Transfer` (no `///` comment required); asserting `impl unsafe` redundantly where fields already
satisfy the property triggers a lint warning (see the table below). The error names the path to the failing part (`Job.counter: Cell<i32>` -> `Cell<i32>.inner:
InteriorMut<i32>`). The list form covers every instance of a generic type; a conditional opt-in
is shown below.

```agni run expect-exit=0
module interior::opt_in;

fn needs_share<T: Share>(value: &T) {}

/// Invariant: `table` points to immutable static data; nothing writes through it.
struct Lookup: unsafe Share, unsafe Transfer {
    table: const u8*;
}

fn main(): i32 {
    let byte: u8 = 7;
    let lookup = Lookup { table: &raw byte };
    needs_share(&lookup);
    return 0;
}
```

```agni expect-error=E0863
module interior::not_share;

import std::cell::Cell;

fn needs_share<T: Share>(value: &T) {}

struct Job {
    id: i32;
    counter: Cell<i32>;
}

fn main() {
    let job = Job { id: 1, counter: Cell::new(0) };
    needs_share(&job);
}
```

A generic type whose safety depends on its arguments opts in conditionally: a statement in the
type's own module whose head names the type's parameters with the bounds an argument needs, again
with a `///` invariant directly above it. `Lock<i32>` is then `Share`, `Lock<Cell<i32>>` is not (E0863
at the use, naming the argument's failing part). Elsewhere the statement is E0415. Std's
`ArrayList<T>` follows `T` this way, so `String`, `Path` and the other owned buffers are both
(a shared allocator sits behind an atomic count). Inside generic code an instance over parameters
is checked on its parts, so `Wrap<T>` is `Share` under a `T: Share` bound:

```agni run expect-exit=0
module interior::conditional;

fn needs_share<T: Share>(value: &T) {}

struct Lock<T> {
    value: T*?;
}

/// Invariant: every access to `value` holds the lock, so threads share a `Lock<T>` when a `T`
/// may move between them.
Lock<T: Transfer> impl unsafe Share;

struct Wrap<T> {
    inner: T;
}

fn share_wrapped<T: Share>(value: &Wrap<T>) {
    needs_share(value);
}

fn main(): i32 {
    let lock = Lock<i32> { value: null };
    needs_share(&lock);
    let wrapped = Wrap<i32> { inner: 3 };
    share_wrapped(&wrapped);
    return 0;
}
```

## Counter-Intuitive Behavior & Watch-Outs

- **`Cell<T>` and `InteriorMut<T>` ARE `Transfer` (when `T: Transfer`), NOT `Share`:** Moving a `Cell<i32>` to another thread is safe because only one owner exists (`Transfer`), whereas sharing `&Cell<i32>` across threads is `E0863`:

```agni run expect-exit=42
module interior::transfer_cell;

import std::cell::Cell;

fn take_transfer<T: Transfer>(v: T): T {
    return move v;
}

fn main(): i32 {
    let c = Cell::new(42);
    let moved = take_transfer(move c);
    return moved.get();
}
```

- **Using `Store<T>` + `Handle<T>` avoids `Shared<Cell<T>>` cycles:** For object graphs and cross-links, store items in `std::collection::store::Store<T>` and pass copyable `Handle<T>` keys instead of reference-counted cells:

```agni run expect-exit=42
module interior::store_graph;

import std::collection::store::Store;

fn main(): i32 {
    var store = Store<i32>::new();
    let h = store.insert(40);
    if let p = store.get_mut(h) {
        *p += 2;
    }
    if let p = store.get(h) {
        return *p;
    }
    return 0;
}
```

- **Mutating behind `&T` without `InteriorMut<T>` is undefined behavior:** Never cast `&raw x` to `T*` to write through `&T` on a plain struct; the compiler attaches `readonly`/`noalias` to `&T` whenever `T` contains no `InteriorMut<T>`.
- **`&mut Cell<T>` is still exclusive:** Having interior mutability via `&Cell<T>` does not relax `&mut Cell<T>`—taking `&mut c` while `&c` is live still fails with `E0202`.
- **`impl unsafe Share` on a generic struct head applies to *every* instantiation:** Writing `struct Box<T> impl unsafe Share` makes `Box<Cell<i32>>` `Share` unconditionally. Use a conditional conformance statement (`Box<T: Share> impl unsafe Share;`) whenever thread safety depends on `T`.
- **`MutexGuard` and `MainThread` cannot stay live across `await` (`E0923`):** Scope locks or `MainThread` handles before suspending in `async fn` ([chapter 26](26-async.md)).

| Diagnostic | Meaning |
|---|---|
| `E0863` | `Share` / `Transfer` bound unmet, missing `///` invariant on `impl unsafe`, or invalid `impl Share` |
| `W0930` | Redundant `impl unsafe Share` / `Transfer` where fields already satisfy the marker structurally |
