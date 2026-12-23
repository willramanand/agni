# Arrays and views

`T[N]` is a fixed-size array stored inline, like a C array but a real value: it copies by value (when `T` is copyable), knows its length, and never decays to a pointer. A *view* is a borrowed window onto contiguous elements: `Slice<T>` reads, and `SliceMut<T>` writes. Views are Rust's `&[T]` and `&mut [T]`, spelled as first-class types. Every index and subslice is bounds-checked.

## Mental Model

Keep these three representations distinct:

- **`T[N]` (inline value):** `N` elements laid out back-to-back directly inside the local variable, parameter, or enclosing struct (`N * size_of<T>()` bytes). Assigning or passing a copyable `T[N]` copies all `N` elements; an array of owning elements (`own Buffer`, structs with `drop fn`) owns each slot and destroys them in reverse index order (`N-1` down to `0`).
- **`Slice<T>` and `SliceMut<T>` (borrowed views):** Two-word fat pointers (`{ ptr, len }`) pointing into elements owned elsewhere (`T[N]`, `ArrayList<T>`, static data, or raw memory). Because a view does not own its elements, it is governed by the borrow rules in [chapter 6](06-borrowing.md): `Slice<T>` is a shared, copyable view; `SliceMut<T>` is an exclusive, move-only view.
- **`ArrayList<T>` (growable heap container):** Covered in [chapter 19](19-collections.md); `&list` and `&mut list` coerce seamlessly into `Slice<T>` and `SliceMut<T>` views so functions taking views work identically over fixed arrays and heap vectors.

## Why This Design

- **Why `T[N]` never decays to `T*`:** C's array-to-pointer decay discards length at the function boundary, inviting buffer overflows and forcing separate `(ptr, len)` parameter pairs everywhere. Requiring `&arr` or `arr[a..b]` keeps the length attached to the view with zero heap allocation.
- **Why `Slice<T>` / `SliceMut<T>` instead of Rust's unsized `[T]`:** Agni avoids unsized dynamically sized types (`DSTs`). Spelling borrowed slices directly as `Slice<T>` and `SliceMut<T>` gives the exact same `{ ptr, len }` ABI as Rust's `&[T]` / `&mut [T]` while keeping every variable and parameter a normal sized type.
- **Why `split_first` / `split_at` panic on empty/bad bounds:** Like indexing (`view[i]`), callers frequently already checked `view.len()`. Panicking on out-of-bounds avoids wrapping every split in an optional when the bounds are already established.
- **Why `@build::embed` produces `Slice<u8>`:** Embedding asset bytes into static read-only program memory lets helper functions return `Slice<u8>` directly with no borrowed parameters and no runtime allocation.

## Coming from C, C++, and Rust

| Concept | C | C++ | Rust | Agni |
|---|---|---|---|---|
| Fixed inline array | `T a[N]` (decays to `T*`) | `std::array<T, N>` | `[T; N]` | `T[N]` (never decays to pointer) |
| Repeat initializer | `{0}` only (non-zero is manual) | `std::array::fill` | `[val; N]` | `[val; N]` (`val` evaluated once) |
| Borrowed slice | `(const T*, size_t)` pair | `std::span<const T>` / `std::span<T>` | `&[T]` / `&mut [T]` | `Slice<T>` / `SliceMut<T>` |
| Bounds check | None (UB) | Unchecked `[]` (`.at()` throws) | Panics on OOB | Compile error `E0501` (const array OOB) or panic `P0006` |
| Split mutable borrow | Manual pointer math | `span::subspan` (unchecked aliasing) | `split_at_mut` / `split_first_mut` | `SliceMut.split_at_mut` / `split_first_mut` / `get_two_mut` |
| Embed binary asset | `#embed` (C23) / `xxd` | Custom build step | `include_bytes!("...")` | `@build::embed("...")` / `@build::embed_text("...")` |

## Fixed arrays

```agni run expect-exit=18
module arrays::basics;

const WIDTH: usize = 4;

fn main(): i32 {
    var cells: i32[WIDTH] = [1, 2, 3, 4];
    let saved = cells;
    cells[0] = 10;
    var total = 0;
    for (var i: usize = 0; i < cells.len(); i += 1) {
        total += cells[i];
    }
    return total - saved[0];
}
```

- `T[N]`: `N` is a constant `usize` expression (`const` names and `+ - * /`), checked at compile time.
- `[a, b, c]` takes its type from context and must have exactly `N` elements. `[value; N]` repeats one value
  (evaluated once): `var row: u8[64] = [0; 64];`.
- `let saved = cells;` copies the whole array; later writes to `cells` do not touch `saved`.
- `.len()` is the length as `usize`; indexes are `usize` too (cast with `as usize` from other integers).
- Arrays can be struct fields, nested (`i32[4][4]`) or optional.

### Arrays of owned elements

Elements may own resources (`own T`, a struct with a destructor, an `own FnMut` handler):

```agni run expect-exit=42
module arrays::owned;

struct Coin {
    value: i32;
}

struct Job {
    cost: own Coin;
}

drop fn Job(self: &mut Job) {}

fn job(cost: i32): Job {
    return { cost: new Coin { value: cost } };
}

fn main(): i32 {
    var jobs: Job[3] = [job(1), job(2), job(3)];
    jobs[1] = job(30); // the old jobs[1] drops after job(30) is built
    let last: &Job = &jobs[2];
    var slots: ((own Coin)?)[4] = [null; 4]; // each slot starts as a fresh null
    slots[0] = new Coin { value: 9 };
    var total = jobs[1].cost.value + last.cost.value;
    if let s = &slots[0] {
        total += s.value;
    }
    return total;
}
```

- At scope end the elements drop in reverse index order (`jobs[2]`, `jobs[1]`, `jobs[0]`). A literal left by
  `try` midway drops the elements already built, in reverse.
- `jobs[i] = v` builds `v` first, then drops the old element, then stores.
- A noncopyable element is borrowed (`&jobs[i]`, `jobs[i].method()`) or replaced, never copied out
  (`let j = jobs[0];` is `E0205`) or moved out (`move jobs[0]` is `E0206`; take it with
  `let old = memory::replace(&mut jobs[0], fresh);` instead, or exchange two with `(&mut jobs[..]).swap(i, j)`).
- `[value; N]` needs a copyable `value`, or `null` for an optional element type.
- An element holding a result (`Result<i32, E>[2]`) gives `E0301`. Handle each result where it is made.

**Not yet (E0901)** An array cannot hold linear elements.

```agni expect-error=E0901
module arrays::linear_array;

fn count<linear T>(items: T[2]): usize {
    return items.len();
}
```

## Bounds checks

A constant index outside the array is a compile error (`E0501`):

```agni expect-error=E0501
module arrays::constant_index;

fn main(): i32 {
    let cells: i32[3] = [1, 2, 3];
    return cells[3];
}
```

A runtime index outside the array traps with `index out of bounds` (`P0006`), in debug and release builds:

```agni run expect-panic="index out of bounds"
module arrays::runtime_index;

fn pick(cells: Slice<i32>, index: usize): i32 {
    return cells[index];
}

fn main(): i32 {
    let cells: i32[3] = [1, 2, 3];
    return pick(&cells, 5);
}
```

## Views

```agni run expect-exit=36
module arrays::views;

type Byte = u8;
type View = Slice<Byte>;
type Edit = SliceMut<Byte>;

fn fill(view: Edit, value: Byte) {
    for (var i: usize = 0; i < view.len(); i += 1) {
        view[i] = value;
    }
}

fn sum(view: View): u32 {
    var total: u32 = 0;
    for (var i: usize = 0; i < view.len(); i += 1) {
        total += view[i] as u32;
    }
    return total;
}

fn main(): u32 {
    var row: Byte[8] = [1; 8];
    fill(row[2..8], 4);
    let head: View = row[0..4];
    return sum(head) + sum(&row);
}
```

- `&array` where a `Slice<T>` is expected forms a shared view of the whole array; `&mut array` (of a `var`)
  forms a `SliceMut<T>`. The same view coercion applies to standard owned containers: `&ArrayList<T>`
  coerces to `Slice<T>`, `&mut ArrayList<T>` coerces to `SliceMut<T>` (or `Slice<T>`), and `&String` /
  `&mut String` coerce to `StringView`. Every coerced view borrows its container under the usual loan
  rules (`E0202` if mutated while the view is live).
- `x[start..end]` is the half-open subview `start..end` of an array or view; it traps (`P0006`) unless
  `start <= end <= len`. On a `var` array or `SliceMut<T>`, `x[start..end]` produces a `SliceMut<T>` when a
  `SliceMut<T>` is expected (and passes wherever `Slice<T>` is expected); without an expected type (such
  as `let head = row[0..4];` or `for (v in row[0..4])`), it defaults to a shared `Slice<T>`.
- Indexing a `Slice<T>` only reads; writing through one is `E0104`. `SliceMut<T>` allows `view[i] = v`.
- Views are borrows: the loan rules of chapter 6 apply. While a `SliceMut<T>` of `row` is live, `row` cannot be
  read or written another way (`E0202`), and a view cannot outlive its array (`E0204`).
- `type Name = Type;` is a transparent alias (both names are the same type); `pub type` exports it.
- A view can contain noncopyable elements and elements with destructors (`Slice<Job>`, an `ArrayList<Job>`'s
  `list.as_slice()`). Such an element follows the array rules above: borrowed (`&view[i]`, `view[i].m()`),
  stored (`view[i] = v` drops the old one after `v`), or taken with `memory::replace`; never moved out.

```agni run expect-exit=12
module arrays::owned_views;

import std::memory;

struct Job { id: i32; }
drop fn Job(self: &mut Job) {}

fn total(view: Slice<Job>): i32 {
    var sum = 0;
    for (var i: usize = 0; i < view.len(); i += 1) {
        sum += view[i].id;
    }
    return sum;
}

fn main(): i32 {
    var jobs: Job[2] = [Job { id: 1 }, Job { id: 2 }];
    let edit: SliceMut<Job> = &mut jobs;
    let old = memory::replace(&mut edit[0], Job { id: 7 });
    return total(&jobs) + old.id + 2;
}
```

**Not yet (E0901)** A view cannot have a linear element type.

```agni expect-error=E0901
module arrays::linear_view;

fn count<linear T>(items: Slice<T>): usize {
    return items.len();
}
```

Reading the array while a mutable view of it is still used later:

```agni expect-error=E0202
module arrays::view_conflict;

fn main(): i32 {
    var row: i32[4] = [0; 4];
    let edit: SliceMut<i32> = &mut row;
    let peek = row[0];
    edit[1] = 2;
    return peek;
}
```

## Loops over ranges and views

`for (x in a..b)` counts from `a` up to, not including, `b`; `a..=b` includes `b`. A literal
bound takes the other bound's type, so `0..view.len()` counts in `usize`. `for (x in xs)` over an
array or a view binds `x: &T` to each element; the loop borrows `xs` until it ends, so the body
cannot change `xs` (E0202). `xs[a..b]`, `xs[..b]`, `xs[a..]` and `xs[..]` slice; there is no
`slice` method. `while let` loops while a pattern matches:

```agni run expect-exit=42
module arrays::loops;

fn sum(view: Slice<i32>): i32 {
    var total = 0;
    for (x in view) {
        total += *x;
    }
    return total;
}

fn at(view: Slice<i32>, i: usize): i32? {
    if (i < view.len()) {
        return view[i];
    }
    return null;
}

fn main(): i32 {
    let row: i32[5] = [1, 2, 3, 4, 5];
    var count = 0;
    for (i in 0..row.len()) {
        count += 1;
    }
    for (i in 1..=3) {
        count += i;
    }
    var i: usize = 0;
    var odd = 0;
    while let v = at(row[1..], i) {
        odd += v % 2;
        i += 1;
    }
    return count + sum(row[..2]) + sum(row[3..]) + odd + 17;
}
```

A range is also a value: `let r = 0..n;` is a `std::ops::Range<T>` (`0..=n` a
`RangeInclusive<T>`) with public `start` and `end` fields, no import needed. A `for` over it
counts a copy, so the range can be looped again or passed on:

```agni run expect-exit=42
module arrays::range_values;

fn window(n: u32): std::ops::Range<u32> {
    return 2..n;
}

fn main(): i32 {
    let r = window(5);
    var total: u32 = 0;
    for (i in r) {
        total += i;
    }
    for (i in r) {
        total += i;
    }
    let digits: std::ops::RangeInclusive<u32> = 1..=4;
    for (d in digits) {
        total += d;
    }
    return (total + r.start + digits.end) as i32 + 8;
}
```

`for (x in &mut xs)`—or `for (x in sm)` directly when `sm` has type `SliceMut<T>`—binds `x: &mut T`, so the
body can write each element. `xs.enumerate()` yields `(usize, Item)` pairs (`for ((i, x) in xs.enumerate())`).
A list (`ArrayList`) loops the same way, by `&T` or `&mut T`, and the same loan rule holds: pushing to the list inside
its own loop is E0202, with a note naming the loop's borrow. Any type implementing
`std::iter::Iterator` (`next(self: &mut Self): Self.Item?`) works too: the loop calls `next` until
it returns `null`. `for (x in it)` takes `it` by value: a copyable iterator is copied (the original
stays as it was), a non-copyable one is written `for (x in move it)` (without `move`, E0205).
`for (x in &mut it)` borrows it, so it can be inspected after the loop:

```agni run expect-exit=42
module arrays::iterate;

import std::collection::ArrayList;
import std::iter;

struct Countdown: iter::Iterator {
    n: i32;
}
type Countdown::Item = i32;

mut fn Countdown.next(): i32? {
    if (self.n == 0) {
        return null;
    }
    self.n -= 1;
    return self.n + 1;
}

fn main(): i32 {
    var list = ArrayList<i32>::new();
    list.push(10);
    list.push(20);
    for (x in &mut list) {
        *x += 1;
    }
    var total = 0;
    for (x in list) {
        total += *x;
    }
    var down = Countdown { n: 3 };
    for (n in &mut down) {
        total -= n;
    }
    return total + down.n + 16;
}
```

The C-style `for (init; condition; step)` stays for loops that are not plain counting. A loop
that only counts, `for (var i = a; i < b; i += 1)` (or `<=`), whose body changes neither `i` nor
`b`, says the same as `for (i in a..b)`: `agni check FILE --lint` and the editor report it as
warning `W0920`, and the editor's quick fix rewrites the head. The lint stays quiet when the range
would count in another type (`var i: u8 = 0; i < 4` counts in `u8`, `0..4` in `i32`). Both loops
below run the same steps:

```agni run expect-exit=20
module arrays::counting;

fn main(): i32 {
    var a = 0;
    for (var i = 0; i < 5; i += 1) {
        a += i;
    }
    var b = 0;
    for (i in 0..5) {
        b += i;
    }
    return a + b;
}
```

## Variadic `params`

A last parameter written `params name: Slice<T>` takes any number of trailing arguments. The caller packs
them into a stack array and passes its view: no allocation, and `f()` passes an empty view. A view you
already have (`Slice<T>`) or an array written `&arr` passes through unchanged:

```agni
module arrays::params;

fn total(params values: Slice<i32>): i32 {
    var sum = 0;
    var i: usize = 0;
    while (i < values.len()) {
        sum += values[i];
        i += 1;
    }
    return sum;
}

fn main(): i32 {
    let rest: i32[2] = [10, 20];
    return total(1, 2, 3) + total() + total(&rest) - 24;
}
```

`params` must be the last parameter, its type must be `Slice<T>` (not `SliceMut<T>`: the caller's array is
invisible, so writes would be lost), and closures cannot take one (`E0124`). Passing a bare array
(`total(rest)`) is `E0102` with the fix "write `&rest`": a borrow is always written.

`params` is a keyword only right before a parameter name, so `fn f(params: i32)` still names a
parameter `params`. Generic elements work too: `fn first<T: Copy>(fallback: T, params xs: Slice<T>): T`
binds `T` from the packed arguments (an empty call with no other source for `T` requires an explicit
type argument). For heterogeneous borrowed interface slices such as `std::sql`'s
`params args: Slice<&SqlEncode>`, each trailing argument coerces to the interface view on the stack
with zero heap allocation, non-`Copy` temporaries drop in LIFO order after the call (or stay live in
an `async` operation frame across `await`), and the packed view cannot escape the call (`E0204`).
Editors show the whole `params xs: Slice<T>` in hover and signature help, and every argument from its
position on highlights it.

## Swapping

Two `&mut` into one array (`&mut a[i]`, `&mut a[j]`) conflict (`E0202`): dynamic indexes may be equal.
The std swaps split the borrow for you:

- `memory::swap(&mut a, &mut b)` exchanges two whole places of any type (like Rust `mem::swap`), so
  double-buffered state is two variables and a swap.
- `memory::replace(&mut place, value)` stores `value` and returns the old value (like Rust `mem::replace`):
  the way to take a noncopyable element out of an array or view.
- `view.swap(i, j)` on a `SliceMut<T>` exchanges two elements of a mutable view (or `(&mut array[..]).swap(i, j)`
  on an array), any element type (moved bitwise, nothing dropped); an index past the end traps (`P0006`),
  `i == j` changes nothing.

```agni run expect-exit=42
module arrays::swaps;

import std::memory;
import std::slice;

fn main(): i32 {
    var front: i32[2] = [1, 2];
    var back: i32[2] = [40, 2];
    memory::swap(&mut front, &mut back);
    (&mut back[..]).swap(0, 1);
    return front[0] + back[1] + 1;
}
```

## Splitting

`slice::split_first<T>(view)` gives `{ first: &T, rest: Slice<T> }` and `slice::split_at<T>(view, mid)`
gives `{ left, right }` (elements `0..mid` and `mid..len`), like Rust `split_first` / `split_at`. Both
parts borrow the view's elements, so the array stays read-only while either lives (`E0202`). An empty view
(`split_first`) or `mid > len` (`split_at`) traps (`P0006`), like indexing: check `len()` first where
Rust would match on `None`.

The exclusive forms are methods on `SliceMut`: `view.split_first_mut()` gives `{ first: &mut T, rest:
SliceMut<T> }` and `view.split_at_mut(mid)` gives two `SliceMut` halves. Both parts can be
written while both live (they never overlap); the array itself is blocked until neither is used
(`E0202`). To keep one mutable part, bind the result and move the field out of that binding.

```agni run expect-exit=42
module arrays::splits_mut;

import std::slice;

fn main(): u32 {
    var xs: u32[4] = [1, 2, 3, 4];
    let s = (&mut xs[..]).split_at_mut(2);
    s.left[0] = s.right[1] * 10;
    s.right[0] = 0;
    return xs[0] + xs[1] + xs[2];
}
```

```agni run expect-exit=42
module arrays::splits;

import std::slice;

fn main(): u32 {
    let xs: u32[4] = [30, 2, 3, 7];
    let s = slice::split_first<u32>(&xs);
    let halves = slice::split_at<u32>(s.rest, 2);
    return *s.first + halves.left[0] + halves.right[0] + 3;
}
```

A shared reference is copyable, so you can read `first` directly from the
call. A mutable view needs a named place to move from.

```agni run expect-exit=42
module arrays::split_fields;

import std::slice;

fn main(): u32 {
    var xs: u32[2] = [40, 0];
    let first = *slice::split_first<u32>(&xs).first;
    let halves = (&mut xs[..]).split_at_mut(1);
    let right = move halves.right;
    right[0] = 2;
    return first + xs[1];
}
```

**Not yet (E0901)** A `move` cannot take a mutable view directly from a call result.

```agni expect-error=E0901
module arrays::move_call_field;

import std::slice;

fn main() {
    var xs: u32[2] = [1, 2];
    let right = move (&mut xs[..]).split_at_mut(1).right;
    right[0] = 3;
}
```

Use `view.get_two_mut(i, j)` on a `SliceMut` to borrow two distinct elements at once. Both
indices must be in bounds and different. Use `view.checked_get_two_mut(i, j)`
when the indices might be invalid.

```agni run expect-exit=42
module arrays::two_elements;

import std::slice;

fn main(): i32 {
    var xs: i32[2] = [1, 2];
    let pair = (&mut xs[..]).get_two_mut(0, 1);
    *pair.first = 40;
    *pair.second = 2;
    return xs[0] + xs[1];
}
```

## Copying and filling

`SliceMut` and `std::slice` have the safe bulk copies (no `unsafe` at the call; each checks its lengths first, then does
one raw copy). Elements must be `Copy`.

- `dest.copy_from(source)` on a `SliceMut<T>` copies every element of `source` into `dest` (one `memcpy`). The
  lengths must match, else `P0009` "copy_from: length mismatch". The views cannot overlap: `dest` is an
  exclusive borrow, so `(&mut a[..]).copy_from(&a)` is `E0202`.
- `dest.fill(value)` on a `SliceMut<T>` stores `value` in every element (one `memset` for a one-byte `T`).
- `slice::copy_within<T>(view, start, end, dest)` copies elements `start..end` to `dest..` in the same
  view (one `memmove`, so the ranges may overlap). `P0009` unless `start <= end <= view.len()` and the
  destination range fits.

Uploading vertices to a mapped GPU buffer is `copy_from` over bytes: `memory::bytes_of(&verts)` views
the array's bytes, the mapped buffer is a `SliceMut<u8>`.

```agni run expect-exit=42
module arrays::copies;

import std::memory;
import std::slice;

struct Vertex {
    x: f32;
    y: f32;
}

fn main(): i32 {
    let verts: Vertex[2] = [Vertex { x: 1.0, y: 2.0 }, Vertex { x: 3.0, y: 4.0 }];
    var mapped: u8[16] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
    (&mut mapped[..]).copy_from(memory::bytes_of(&verts));
    var row: i32[5] = [1, 2, 3, 4, 5];
    (&mut row[3..5]).fill(0);
    slice::copy_within<i32>(&mut row, 0, 3, 2);
    return row[2] + row[3] + row[4] + 36 + (mapped[3] as i32) - 63;
}
```

## Growable lists

`std::collection::ArrayList<T>`, the growable list (push / pop / insert / remove, `try_` forms, allocators), has its own chapter: [Collections: `ArrayList`](19-collections.md).

## Embedding files

`@build::embed("path")` puts a file's bytes into the program at compile time as a static, read-only
`Slice<u8>` (no allocation, no file read at run time; Zig `@embedFile`, Rust `include_bytes!`, C23
`#embed`). `@build::embed_text("path")` gives a `StringView` instead and fails the build when the file is
not valid UTF-8 (`E0894`). The path is relative to the source file.
Embedded bytes live for the whole program, so a function can return
their view without taking a borrowed parameter.

```agni file=greeting.txt
hello
```

```agni run expect-exit=6 file=main.agni
module arrays::embedded;

fn greeting(): Slice<u8> {
    return @build::embed("greeting.txt");
}

fn main(): i32 {
    let bytes = greeting();
    let text = @build::embed_text("greeting.txt");
    if (bytes[0] != b'h') {
        return 1;
    }
    return text.byte_len() as i32;
}
```

Build inputs are trusted only inside the package, so the path must stay in it: no absolute path, `/`
separators only, no device names (`NUL`, `COM1`) or `:` streams, and the file it resolves to, after every `..`,
symlink or junction, must lie inside the package root (`E0890`). A file in `src/` can embed
`"../assets/logo.png"` from the package root; `"../../secret.txt"` past the root is refused. A missing file or a directory is
`E0891`; a file over 4 GiB - 1 bytes is `E0892`. Editing an embedded file rebuilds what uses it, like editing
source.

Note: `@build::embed` and `@build::embed_text` paths cannot escape the owning package root by design (`E0890`). To share embedded assets across packages in a workspace, export `pub const DATA: Slice<u8> = @build::embed("...");` from the owning package.

```agni expect-error=E0890
module arrays::escape;

fn main(): i32 {
    let secret = @build::embed("../../secret.txt");
    return secret.len() as i32;
}
```

**Not yet (E0901)** `@build::embed` cannot take an explicit alignment.

```agni file=greeting.txt
hello
```

```agni expect-error=E0901 file=main.agni
module arrays::aligned_embed;

fn main() {
    let bytes = @build::embed("greeting.txt", align = 16);
}
```

## Counter-Intuitive Behavior & Watch-Outs

- **Untyped `var_arr[a..b]` defaults to `Slice<T>`, not `SliceMut<T>`:** Even when `var_arr` is `var`, writing `let s = var_arr[0..2];` or `for (x in var_arr[0..2])` without a `SliceMut<T>` type annotation infers `Slice<T>`, so mutating through it fails with `E0104`. Supply `SliceMut<T>` explicitly (`let s: SliceMut<T> = var_arr[0..2];`) or use `for (x in &mut var_arr)`:

```agni run expect-exit=42
module arrays::slicemut_for;

fn main(): i32 {
    var xs: i32[3] = [10, 20, 10];
    let sm: SliceMut<i32> = xs[0..3];
    for (x in sm) {
        *x += 1;
    }
    var sum = 0;
    for ((i, v) in xs.enumerate()) {
        sum += *v + (i as i32) - 1;
    }
    return sum - 1;
}
```

- **Writing into an array of borrows unions the loans:** When an array holds borrowed values (such as `StringView[4]`), assigning `arr[i] = new_view` adds `new_view`'s loan alongside existing elements' loans because the checker does not separate dynamic indices.
- **Two `&mut arr[i]` borrows conflict (`E0202`):** Even if `i != j` at runtime, dynamic indices conservatively overlap; use `SliceMut.get_two_mut` / `SliceMut.split_at_mut` / `SliceMut.swap` instead.
- **Moving out of a noncopyable array or view fails (`E0206`):** `move arr[0]` is rejected; use `memory::replace(&mut arr[0], replacement)` to extract an owned element while leaving the slot initialized.
- **Copyable iterators loop over a copy:** Writing `for (x in it)` on a copyable `Iterator` (such as a `Range` or a small value iterator) leaves `it.n` unchanged afterwards; write `for (x in &mut it)` if you want to inspect the iterator's final state.
- **Repeating noncopyable values in `[val; N]` is rejected:** `[val; N]` requires a copyable `val` (or `null` for an optional element type `((own T)?)[N]`, where each slot receives a fresh `null`).
- **`slice::split_*` panics (`P0006`) instead of returning `T?`:** Always check `view.len()` before calling `split_first` / `split_at` / `split_first_mut` / `split_at_mut` on possibly empty views.

| Lint / Diagnostic | Trigger on views & containers |
|---|---|
| `W0920` | Counting C-style `for (var i = a; i < b; i += 1)` replaceable with `for (i in a..b)` |
| `W0936` | Outer method or field on a wrapper implementing `std::ops::Deref` shadows a member of its `Deref` target (outer wins) |
