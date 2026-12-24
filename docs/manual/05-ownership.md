# Ownership and moves

Agni has no garbage collector and no hidden reference counting. Every value has one owner at a time, and an owner cleans up its value at scope exit unless ownership moves somewhere else first. Write `move` to transfer an existing noncopyable owner into a binding or function call; when returning an owner directly, you can omit `move`.

## Mental Model

Think of **ownership** as responsibility for cleanup:

- **Inline values vs. heap owners (`own T`):** Most values (`i32`, `Position`, `T[N]`) live directly inline in their owner's stack slot or enclosing struct. Writing `new T { ... }` allocates `T` on the global heap and hands back `own T`—a single-pointer handle whose sole job is to free that heap block when the handle goes away. Moving an `own T` copies only the pointer; the heap payload never moves in memory.
- **One owner, zero double-frees:** When you `move` a value into another variable or function, the old variable becomes **uninitialized** (empty). At scope exit, Agni destroys only variables that still hold a value. Unlike C++, there is no "moved-from shell" left behind to clean up.
- **Copy vs. move:** Small, self-contained values (numbers, `bool`, shared references `&T`, raw pointers, fixed arrays of copyable elements, and copyable structs) duplicate trivially—reading or passing them copies their bytes and leaves the original intact. Resource-owning values (`own T`, `&mut T`, structs with `drop fn` or `linear`, and aggregates containing them) cannot be duplicated silently, so transferring them invalidates the source.
- **Compiler-tracked states:** Along every control-flow path, the compiler tracks each variable and struct field as *initialized*, *moved*, *partially moved*, or *maybe moved* (moved on only some incoming branches).

## Why This Design

- **Explicit `move` at calls and assignments, implicit on `return`:** In Rust, passing a non-`Copy` variable `f(buf)` silently moves `buf`, forcing readers to check `f`'s signature to know whether `buf` is still alive. In C++, `std::move(buf)` is just a cast, and forgetting it silently copies, while remembering it leaves a valid-but-unspecified object whose destructor still runs. Agni requires `move buf` at call sites and assignments so ownership transfer is obvious locally, while omitting `move` on `return` (and `=>`, `return ok(buf)`, `return err(e)`) because the current function frame is ending anyway.
- **Separate `new` (trap) and `try new` (fallible):** Heap allocation uses `new T { ... }` when out-of-memory should trap immediately, and `try new T { ... }` inside `fails AllocError` functions when callers recover from allocation failure—avoiding hidden exceptions or nullable pointers on every allocation.
- **No hidden reference counting:** Shared ownership (`Shared<T>` / `AtomicShared<T>`) is an explicit library choice in [chapter 14](14-unsafe-raw-memory.md#shared-ownership), so ordinary values pay zero atomic or counter overhead.

## Coming from C, C++, and Rust

| Concept | C | C++ | Rust | Agni |
|---|---|---|---|---|
| Heap owner | `malloc` / `free` (manual) | `std::unique_ptr<T>` | `Box<T>` | `own T` via `new T { ... }` |
| Transfer ownership | Copy pointer, track owner by hand | `std::move(x)` (leaves hollow `x`, destructor still runs) | `f(x)` / `let y = x` (implicit move) | `f(move x)` / `let y = move x` (source dead; `return x` may omit `move`) |
| Copy vs. move | `memcpy` everything | Copy constructor vs. move constructor | `Copy` trait (opt-in `#[derive(Copy)]`) | Structural `Copy` on private types; explicit `impl Copy` on `pub` types |
| Use after move | Silent dangling pointer / double-free | Undefined/unspecified state (compiles!) | Compile error (`E0382`) | Compile error (`E0201` definite, `E0203` conditional) |
| Partial field move | Manual | Moves field, whole struct destructor still runs | Moves field if struct has no `Drop` | `move x.f` allowed if no `drop fn` (`E0206` otherwise) |
| OOM handling | Returns `NULL` | Throws `std::bad_alloc` | Aborts (`Box::new`) or `try_reserve` | `new` traps (`P0005`); `try new` returns `AllocError` |

## Formal ownership state machine

For every local place and struct field along each control-flow graph (CFG) edge, the borrow checker tracks an ownership state lattice:

| State | Meaning | Read / borrow | Move out | Reassign (`var`) | Scope-exit cleanup |
|---|---|---|---|---|---|
| `Owned` | Place holds a fully initialized value | Allowed (subject to loan conflicts `E0202`) | Allowed (`move x`, transitions to `Moved`) | Drops old value (if any), stores new | Runs `drop fn` / frees `own` |
| `Moved` | Value unconditionally transferred out | `E0201` | `E0201` | Restores `Owned` | Skipped (new owner cleans up) |
| `PartiallyMoved` | One or more fields moved out of a struct without `drop fn` | Unmoved fields allowed; whole struct `E0206` | Other unmoved fields allowed; whole `E0206` | Assigning missing field restores `Owned` when all filled | Drops only remaining `Owned` fields |
| `MaybeMoved` | Join state when incoming CFG edges disagree (`Owned` ⊔ `Moved`) | `E0203` | `E0203` | Restores `Owned` | Conditional via compiler drop flag |

### Move-only vs. `Copy` criteria

| Type | Classification | Reason |
|---|---|---|
| Scalars (`i8`..`u128`, `f16`..`f64`, `bool`, `char`), raw pointers | `Copy` | Bitwise copy is complete and independent |
| `&T`, `Slice<T>`, `StringView`, `CStr`, `WStr` | `Copy` | Shared read-only view; carries loans but no unique cleanup |
| `&mut T`, `SliceMut<T>` | Move-only | Exclusive aliasing invariant forbids duplication |
| `own T`, `own I`, `ArrayList<T>`, `String` | Move-only | Single heap owner; duplication would double-free |
| Any type with `drop fn` or `linear` | Move-only | Custom cleanup or consumption obligation runs exactly once |
| Private `struct` / `enum` / `T[N]` | `Copy` iff all fields `Copy`, no `drop fn`, not `linear` | Structural capability derivation |
| `pub struct` / `pub enum` | Explicit `impl Copy` required for external callers | Prevents silent API breakage when adding owning fields |

### Return-value move elision

Returning a non-copyable local, by-value parameter, or owned field directly (`return x;`, `return self.left;`, `=> x`, `return ok(x);`, `return err(e);`, or through `if`/`match` arms and optional promotion) implicitly transfers ownership without requiring `move`—writing a redundant `move` triggers lint `W0939`. Elision applies *only* where an explicit `move` would be legal: borrowed receivers (`self: &Pair` -> `E0206`), pending `defer` readers (`E0201`), statics (`E0205`), and types with `drop fn` (for field extraction, `E0206`) still reject it.

## Copy types and move types

A type is *copyable* when copying its bytes is enough. Examples include integers, floats, `bool`, shared
references, fixed arrays of copyable elements and structs with copyable fields and no destructor (chapter 4).
Assignment and argument passing copy them, and the original stays usable.

A type that owns a resource is a *move type*. The basic owner is `own T`: a heap-allocated `T` made with
`new`, freed when its owner goes away. A struct with an `own` field, or with a destructor (chapter 7), is a
move type too.

```agni run expect-exit=42
module ownership::basics;

struct Counter {
    value: i32;
}

fn Counter::create(): own Counter {
    return new Counter { value: 40 };
}

mut fn Counter.add(amount: i32) {
    self.value += amount;
}

fn main(): i32 {
    var counter = Counter::create();
    counter.add(2);
    let transferred = move counter;
    return transferred.value;
}
```

- `new Counter { ... }` allocates and returns `own Counter`. Allocation failure is a runtime trap (`P0005`),
  never a null owner. Inside a function that fails `std::memory::AllocError` (or a type wrapping it),
  `try new Counter { ... }` returns the allocation failure instead of trapping.
- Fields and methods reach through the owner: `counter.add(2)` and `transferred.value` work on the `Counter`
  inside. `&counter` and `&mut counter` coerce to `&Counter` / `&mut Counter` where a payload reference is
  expected (write `&*counter` when no expected type guides it, or `&(own Counter)` to borrow the handle itself).
- `move counter` hands ownership to `transferred`. The heap value is freed once, when `transferred` goes out of
  scope at the end of `main`.

```agni run expect-exit=42
module ownership::fallible_new;

import std::memory::AllocError;

struct Counter {
    value: i32;
}

fn read_value(c: &Counter): i32 {
    return c.value;
}

fn make_counter(v: i32): own Counter fails AllocError {
    let c = try new Counter { value: v };
    return ok(c);
}

fn main(): i32 {
    return match make_counter(42) {
        ok(c) => read_value(&c),
        err(_) => 1,
    };
}
```

## Moves at calls and returns

Use `move` to assign an existing noncopyable value or pass it by value. In `return consume(move buffer);`,
the function returns the result of `consume`. The ordinary call still needs an explicit transfer of `buffer`.

```agni run expect-exit=7
module ownership::explicit;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let buffer = new Buffer { size: 7 };
    return consume(move buffer);
}
```

Leaving out `move` on that call argument gives `E0205`.

```agni expect-error=E0205
module ownership::implicit;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let buffer = new Buffer { size: 7 };
    return consume(buffer);
}
```

A fresh value needs no `move`. For example, `consume(new Buffer { size: 7 })` passes a temporary.

When you return a noncopyable local, a by-value parameter or a field you own, the return can transfer it
directly. In this example, `take_left` owns its receiver. The caller gets `left`, and `right` is cleaned up
when the method returns. Writing `return move self.left;` has the same effect.

```agni run expect-exit=7
module ownership::return_field;

struct Buffer {
    size: i32;
}

struct Pair {
    left: own Buffer;
    right: own Buffer;
}

move fn Pair.take_left(): own Buffer {
    return self.left;
}

fn main(): i32 {
    let pair = Pair { left: new Buffer { size: 7 }, right: new Buffer { size: 9 } };
    let buffer = (move pair).take_left();
    return buffer.size;
}
```

The same rule applies to the result of a function or closure written with `=>`, to the selected value
of a returned `if` or `match`, and to built-in result payloads such as `return ok(buffer);` and
`return err(problem);`. Parentheses and an implicit conversion to an optional preserve the rule.
An ordinary block still needs `return` to deliver a value. If a closure returns an owner captured
from outside its body, transfer it into the closure explicitly with `[move name]`. Returning that
owner consumes the closure. See [Move captures](18-closures.md#move-captures).

Omit `move` only where the explicit move would be legal. A borrowed receiver cannot give away its
owned field. A pending `defer` that reads the field can also prevent the move. Rules for statics,
indexed elements and types with destructors still apply. Returning a value keeps the usual rules for
copying, borrowing and cleanup. The last use of a value elsewhere never implies a move.

## Use after move

After `move x`, `x` holds nothing. Reading it is `E0201`:

```agni expect-error=E0201
module ownership::after_move;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let buffer = new Buffer { size: 7 };
    let first = consume(move buffer);
    return first + buffer.size;
}
```

When the move happens on only some paths (inside an `if`, say), a later use is `E0203`: the compiler cannot
know whether the value is still there.

```agni expect-error=E0203
module ownership::maybe_moved;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let buffer = new Buffer { size: 7 };
    var total = 0;
    if (total == 0) {
        total = consume(move buffer);
    }
    return total + buffer.size;
}
```

A `var` that was moved from can be given a new value and is usable again afterwards:

```agni run expect-exit=8
module ownership::reassigned;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    var buffer = new Buffer { size: 7 };
    let first = consume(move buffer);
    buffer = new Buffer { size: 1 };
    return first + buffer.size;
}
```

## Moving one field

`move x.field` moves a single field out of a struct (one without a custom destructor). The other fields stay
usable and are cleaned up at scope end; using the whole struct afterwards is `E0206`.

```agni run expect-exit=5
module ownership::partial;

struct Buffer {
    size: i32;
}

struct Pair {
    left: own Buffer;
    right: own Buffer;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let pair: Pair = { left: new Buffer { size: 2 }, right: new Buffer { size: 3 } };
    let left = consume(move pair.left);
    return left + pair.right.size;
}
```

An [array of owners](11-arrays-views.md#arrays-of-owned-elements) drops
its elements in reverse order. You can borrow each element in place.

```agni run expect-exit=5
module ownership::owner_array;

struct Buffer { size: i32; }

fn main(): i32 {
    let buffers: (own Buffer)[2] = [new Buffer { size: 2 }, new Buffer { size: 3 }];
    return buffers[0].size + buffers[1].size;
}
```

**Not yet (E0901)** You cannot move a field out through an owning handle.

```agni expect-error=E0901
module ownership::owned_field;

struct Buffer { size: i32; }
struct Holder { buffer: own Buffer; }

fn main() {
    let holder = new Holder { buffer: new Buffer { size: 2 } };
    let buffer = move holder.buffer;
}
```

For moves through a reference, see the [borrowing rules](06-borrowing.md).

## Destructuring a struct

`let T { a, b: x, .. } = move v;` takes a struct apart in one statement: each listed field moves into its own
binding (`b: x` renames it, `var` makes the bindings mutable), and `..` drops the fields you leave out, at the
end of the statement. Without `..` every field must be listed. The struct itself is gone afterwards: its
destructor does not run, and a linear value counts as consumed. That is why destructuring a linear struct or one
with a destructor is allowed only in the type's own module (`E0208` / `E0206` elsewhere); other structs can be
destructured wherever their fields are visible.

```agni run expect-exit=42
module ownership::destructure;

struct Buffer {
    size: i32;
}

struct Frame {
    pixels: own Buffer;
    width: i32;
    height: i32;
}

fn main(): i32 {
    let frame: Frame = { pixels: new Buffer { size: 40 }, width: 2, height: 1 };
    let Frame { pixels, width: w, .. } = move frame;
    return pixels.size + w;
}
```

`..` cannot hide a linear field (it would drop it unconsumed):

```agni expect-error=E0208
module ownership::destructure_rest;

linear struct Token {
    id: u32;
}

move fn Token.redeem() {
}

struct Ticket {
    token: Token;
    seat: u32;
}

fn main() {
    let ticket = Ticket { token: Token { id: 1 }, seat: 4 };
    let Ticket { seat, .. } = move ticket;
}
```

## Counter-Intuitive Behavior & Watch-Outs

- **Reinitializing a moved field restores the whole struct:** On a `var` struct without a destructor, moving one field (`move p.left`) leaves a hole (`E0206` if you use `p` as a whole), but assigning a fresh value back into `p.left` fills the hole so `p` is complete again:

```agni run expect-exit=42
module ownership::restore_field;

struct Buffer {
    size: i32;
}

struct Pair {
    left: own Buffer;
    right: own Buffer;
}

fn consume(b: own Buffer): i32 {
    return b.size;
}

fn main(): i32 {
    var pair = Pair { left: new Buffer { size: 2 }, right: new Buffer { size: 30 } };
    let first = consume(move pair.left);
    pair.left = new Buffer { size: 10 };
    return first + pair.left.size + pair.right.size;
}
```

- **Partial moves out of a type with `drop fn` fail (`E0206`):** Even if you only touch one field, a custom destructor expects every field to be intact when it runs. Move the whole value instead, or destructure it inside its defining module (`let T { ... } = move v;`, which skips `drop fn`). Destructuring a type with `drop fn` from another module is `E0206`.
- **Conditional moves invalidate across the merge (`E0203`):** Even when an `if` condition is false at runtime, moving a variable inside one branch marks it *maybe moved* after the `if`. Reading it afterwards is `E0203`; at runtime the compiler tracks a drop flag so it cleans up the variable only if the branch did not run.
- **Implicit `return` moves respect pending `defer` and receivers:** Omitting `move` on `return` is only shorthand for `return move ...`. A borrowed receiver (`self: &Pair`) cannot return `self.left` (`E0206`), and a `defer` body that reads a local at scope exit makes moving that local out on `return` an `E0201`.
- **Dropping early uses `discard move x`, never `let _ = x`:** Writing `discard x` on a noncopyable owner without `move` is `E0205`; write `discard move x;` to run its cleanup immediately. Writing `let _ = x;` is a syntax error (`E0003`).
- **Statics cannot be moved (`E0205`):** A `static` item lives for the entire program; borrow it with `&` instead of moving out of it.
- **`pub struct` does not imply `Copy`:** Private structs infer `Copy` structurally from their fields, whereas a `pub struct` only exposes `Copy` to external callers when it explicitly declares `impl Copy` (such as `pub struct Point impl Copy`).
- **Last use never auto-moves:** Even if a binding is never mentioned again after `consume(x)`, you must still write `consume(move x)` (`E0205` otherwise).

## Diagnostic code matrix

| Code | Condition | Fix / rule |
|---|---|---|
| `E0201` | Read, borrow, or move of a definitely `Moved` value (incl. `defer`-held local, `FnOnce` called twice) | Reassign `var`, borrow earlier, or clone/reorder |
| `E0202` | Access or move conflicts with a live loan | End loan before access or split disjoint fields |
| `E0203` | Use of a `MaybeMoved` value after diverging branches | Ensure all branches move or none do, or reassign |
| `E0204` | Reference escapes source or violates `from` contract | Return owned value or update `from` clause |
| `E0205` | Implicit move without `move`, moving a `static`, or closure moving borrowed capture | Write `move x` (or `[move x]` in closure) |
| `E0206` | Whole-struct use after partial move, partial move from `drop fn` type, or `move a[i]` | Restore moved field, move whole value, or destructure in defining module |
| `E0207` | Borrow-carrying type placed in ordinary `struct`/`enum`, `own`, `new`, or global | Declare enclosing aggregate `ref struct`/`ref enum`, or store owned data |
| `W0939` | Lint: redundant `move` in implicit return position | Remove redundant `move` |
