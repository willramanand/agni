# 8. Ownership and Moves

Every value your program creates lives in memory — and eventually that memory needs to be freed.
Different languages solve this in different ways:

- **Manual memory (C / C++)**: you call `free` yourself. Forget once and you leak memory; call it
  twice and you crash or corrupt data.
- **Garbage collection (Python / Java / Go)**: a background collector periodically scans memory and
  frees unused objects. Easy to write, but adds memory overhead and unpredictable pauses.
- **Ownership (Agni / Rust)**: **every heap value has exactly one owner**. When that owner goes out
  of scope, the compiler automatically frees it — right then, deterministically, with zero garbage
  collector!

## Copy types vs owned types

Small plain data (integers, floats, `bool`, `char`, and structs containing only those) is cheap to
duplicate. Agni **copies** them automatically when you assign or pass them to a function:

- `let b = a;` on an `i32` leaves both `a` and `b` completely valid and independent.

Types that manage resources — like heap allocations (`own T`), growable text (`String`), lists
(`ArrayList<T>`), or files — are **move types**. Duplicating them silently would be slow or would
create two variables fighting over who gets to free the same memory!

## Heap allocation with `own T` and `new`

To put a value on the heap with a single clear owner, wrap its type in **`own T`** and create it
with **`new`**:

```agni run expect-output
module tour::own_new;

import std::io;

struct Score {
    points: i32;
}

fn read_points(s: own Score): i32 {
    // `s` is owned by this function and freed automatically when it returns.
    return s.points;
}

fn main() fails io::IoError {
    let s: own Score = new Score { points: 42 };
    let pts = read_points(move s);
    try io::println($"points={pts}");
    return ok();
}
```

```output
points=42
```

Notice we didn't write a single `free` or `delete`! When `read_points` returns, `s`'s heap memory
is freed automatically.

## Explicit `move`

When you transfer ownership of a local variable to another variable or function, Agni asks you to
write **`move`**. Why? Because it makes ownership hand-offs impossible to miss when reading code —
you can immediately see which variable just gave away its value!

(A brand-new value like `read_points(new Score { points: 42 })` has no previous variable, so it
doesn't need `move`.)

Forgetting `move` when passing or assigning a move type is caught at compile time (`E0205`):

```agni expect-error=E0205
module tour::missing_move;

struct Boxed {
    value: i32;
}

fn take(b: own Boxed): i32 {
    return b.value;
}

fn main(): i32 {
    let b = new Boxed { value: 7 };
    return take(b);
}
```

## Single owner: no use after move

Once you move a value out of `a`, **`a` no longer owns it**, so using `a` afterward is forbidden
(`E0201`). That single rule prevents use-after-free and double-free bugs completely before your
program ever runs!

```agni expect-error=E0201
module tour::use_after_move;

struct Boxed {
    value: i32;
}

fn main(): i32 {
    let first = new Boxed { value: 10 };
    let second = move first;
    return first.value + second.value;
}
```

## Returning ownership

Functions can also hand ownership *back* to their caller. You can return a newly created `new T`
or an owned local variable directly:

```agni run expect-output
module tour::return_own;

import std::io;

struct Counter {
    value: i32;
}

fn make_counter(start: i32): own Counter {
    return new Counter { value: start };
}

fn bump(var c: own Counter, amount: i32): own Counter {
    c.value += amount;
    return c;
}

fn main() fails io::IoError {
    let c1 = make_counter(10);
    let c2 = bump(move c1, 32);
    try io::println($"counter={c2.value}");
    return ok();
}
```

```output
counter=42
```

When `main` finishes, `c2` goes out of scope and its heap memory is freed automatically.

## Key takeaways

- Plain value types copy automatically; resource-owning types move.
- `own T` puts a single-owner value on the heap, created with `new T { ... }`.
- Every value has one owner at a time. When that owner's scope ends, Agni frees it automatically —
  no garbage collector pauses, and no manual `free`.
- Write `move x` to transfer a move type to another variable or consuming call (`E0205` if omitted).
- Using a variable after moving it out is a compile error (`E0201`).

## Try it

1. Create `let a = new Score { points: 5 };`, move it into `let b = move a;`, and print `b.points`.
2. Try printing `a.points` afterward and read the compiler's `E0201` explanation.
3. Run `agni explain E0205` in your terminal to see how Agni describes missing `move`.

## Go deeper

- [Manual Ch. 5: Ownership and moves](../manual/05-ownership.md)
- [Manual Ch. 7: Cleanup (`defer` and destructors)](../manual/07-cleanup.md)
