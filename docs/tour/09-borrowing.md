# 9. Borrowing

If you had to `move` ownership into every function just to read a value, you'd constantly have to
pass the value back out again. That would be exhausting!

Instead, Agni lets you **lend** a value temporarily without giving up ownership. This is called
**borrowing**.

## Shared (`&T`) vs exclusive (`&mut T`) loans

Think of borrowing like lending a notebook:

- **`&T` (shared borrow):** Many readers can look at the notebook at the same time, and **nobody**
  can scribble in it while they're reading.
- **`&mut T` (exclusive borrow):** One person can write in the notebook, and **nobody else** can
  read or write it until they hand it back.

That one rule (*many readers OR one writer, never both at once*) eliminates a whole family of bugs
where data changes out from under you while you're inspecting it.

```agni run expect-output
module tour::borrow_basics;

import std::io;

struct Stats {
    hits: i32;
}

fn read_hits(s: &Stats): i32 {
    return s.hits;
}

fn record_hit(s: &mut Stats) {
    s.hits += 1;
}

fn main() fails io::IoError {
    var stats = Stats { hits: 0 };
    record_hit(&mut stats);
    record_hit(&mut stats);
    let r1 = &stats;
    let r2 = &stats;
    try io::println($"hits={read_hits(r1)} (also {r2.hits})");
    return ok();
}
```

```output
hits=2 (also 2)
```

Notice that `&` and `&mut` are written explicitly at call sites (method receivers like
`stats.hits()` borrow automatically, while regular function arguments stay visibly marked).

### Caught at compile time: conflicting borrows

If you hold a shared borrow `r = &x` and try to modify `x` while `r` is still going to be used, the
compiler stops you (`E0202`):

```agni expect-error=E0202
module tour::borrow_conflict;

fn main(): i32 {
    var x = 1;
    let r = &x;
    x = 2;
    return *r;
}
```

As soon as `r`'s last use has passed, you're completely free to modify `x` again — Agni tracks loans
based on where references are actually used.

## Returning borrows with `from` (no lifetime annotations!)

In Rust, returning a reference chosen from two inputs requires lifetime syntax like
`fn f<'a>(a: &'a T, b: &'a T) -> &'a T`.

**Agni has zero lifetime annotations (`'a`).** When a function returns a borrow, you simply name
which parameter it comes **`from`**:

```agni run expect-output
module tour::borrow_from;

import std::io;

struct Runner {
    score: i32;
}

fn higher(a: &Runner, b: &Runner): &Runner from a, b {
    if (a.score >= b.score) {
        return a;
    }
    return b;
}

fn main() fails io::IoError {
    let alice = Runner { score: 42 };
    let bob = Runner { score: 37 };
    let winner = higher(&alice, &bob);
    try io::println($"winner score={winner.score}");
    return ok();
}
```

```output
winner score=42
```

(When a function returns a borrow from its *only* borrowed input, `from` is optional — Agni knows
where it came from automatically!)

## Holding borrows inside a struct: `ref struct`

Sometimes you want a helper struct — like a cursor, parser, or view — to hold a borrowed reference
or slice without copying the underlying data. Mark it **`ref struct`** so both the compiler and
readers know it borrows from somewhere else:

```agni run expect-output
module tour::ref_struct_demo;

import std::io;

ref struct Cursor {
    data: Slice<i32>;
    pos: usize;
}

mut fn Cursor.next(): i32? {
    if (self.pos >= self.data.len()) {
        return null;
    }
    let v = self.data[self.pos];
    self.pos += 1;
    return v;
}

fn main() fails io::IoError {
    let nums: i32[3] = [10, 20, 30];
    var cur = Cursor { data: &nums, pos: 0 };
    var sum = 0;
    while let v = cur.next() {
        sum += v;
    }
    try io::println($"sum={sum}");
    return ok();
}
```

```output
sum=60
```

Because `Cursor` is a `ref struct`, the compiler guarantees `cur` can never outlive `nums` — and
prevents `nums` from being mutated while `cur` still exists.

## Key takeaways

- `&T` is a shared read-only loan; `&mut T` is an exclusive read-write loan.
- Many readers OR one writer may be active at the same time — never both (`E0202`).
- Agni needs no `'a` lifetime annotations. Use `from a` (or `from a, b`) when returning a borrow
  from specific inputs.
- Use `ref struct` whenever a struct stores borrowed fields like `&T`, `Slice<T>`, or `StringView`.

## Try it

1. Write `fn reset(n: &mut i32)` that sets `*n = 0;` and call it on a `var x = 10;`.
2. Write `fn shorter(a: StringView, b: StringView): StringView from a, b` returning the shorter text.
3. Build a `ref struct PairView { first: &i32; second: &i32; }` and read both fields.

## Go deeper

- [Manual Ch. 6: Borrowing and `from`](../manual/06-borrowing.md)
