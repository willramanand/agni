# Borrowing and `from`

A reference lets code read or mutate a value without owning it. Agni checks every reference at compile time with zero runtime overhead and no lifetime parameters (`'a`). On methods with a borrowed receiver, a returned reference borrows from `self` by default; on free functions, it borrows from the sole borrowed input—or the union of all borrowed inputs when there are two or more. Write `from` whenever you want to narrow that default to specific inputs or a field path.

## Mental Model

Think of borrowing as **checked temporary access** governed by four simple rules:

1. **Aliasing XOR mutation:** At any moment in a function, a memory *place* (a variable, struct field, or array) can have either **any number of shared readers (`&T`)** or **one exclusive writer (`&mut T`)**, never both at once. Disjoint struct fields (`&mut s.a` and `&s.b`) are separate places and can be borrowed independently.
2. **Loans live until their last transitive use:** Taking `&x` or `&mut x` starts a *loan* on `x`. That loan stays active only until the last point where any variable, view, or `ref struct` holding it is used—not until the closing `}` of the block. (The one exception is a value with a destructor `drop fn`, whose cleanup reads its fields at scope exit.)
3. **Borrowed values cannot escape to owned storage:** Any value that holds a reference—a `&T`, a `Slice<T>`, a `StringView`, or a `ref struct` / `ref enum`—cannot outlive the source it borrows from and cannot be placed inside heap owners (`own T`, `new`, `ArrayList`, `Shared`), globals/statics, or ordinary structs.
4. **Signatures describe source dependencies, not lifetime variables:** Instead of naming abstract lifetimes, a function signature declares *which input* a returned reference depends on via `from NAME`. Inside the caller, only the listed input(s) remain borrowed while the returned reference is in use.

## Why This Design

- **Why `from` clauses instead of Rust-style `'a` lifetime annotations?** In most real code, a returned reference simply aliases `self` or one parameter. Naming the parameter directly (`from second`, `from self.text`) avoids inventing lifetime parameters, lifetime bounds (`'a: 'b`), and lifetime elision puzzles. The deliberate tradeoff is **one-scope aggregation**: a `ref struct` merges all loans stored in it into a single lifetime set, so if two independent borrows share one `ref struct`, both owners stay borrowed until the whole struct's last use. When you need independent lifetimes inside a long-lived structure, split the struct or store handles (`Store<T>` / `Handle<T>`).
- **Why explicit `ref struct` / `ref enum` on public types, yet per-instance inference on generics?** Marking a public aggregate `ref struct` makes "this type borrows" an explicit API commitment so adding a private borrowed field cannot break downstream callers silently. Meanwhile, generic wrappers written with `<ref T>` (such as `Wrap<ref T>`) remain owned when instantiated with owned types (`Wrap<u32>`) and act as borrowed only when instantiated with borrowed types (`Wrap<&u32>`), eliminating duplicate owned/borrowed container types.
- **Why `<ref T>` on generic parameters?** Unmarked generic parameters `T` promise that `T` carries no borrows, allowing generic code to put `T` in `new`, `Shared<T>`, or threads freely. Adding `<ref T>` tells callers and the compiler that the body respects borrowed storage limits.
- **Why field-scoped receivers (`.{...}`)?** In Rust and C++, calling `self.helper()` borrows the entire `*self`, causing friction when another field of `self` is already borrowed. Agni infers field-level receiver usage within a module and lets `pub fn` methods publish explicit `.{field, &other}` contracts.

## Coming from C, C++, and Rust

| Concept | C | C++ | Rust | Agni |
|---|---|---|---|---|
| Borrow syntax | `const T*` / `T*` (nullable, unchecked) | `const T&` / `T&` (non-null, unchecked) | `&T` / `&mut T` (checked) | `&T` / `&mut T` (non-null, checked) |
| Aliasing & mutation | Unrestricted (strict aliasing UB) | Unrestricted (iterator invalidation UB) | Shared XOR mutable (checked) | Shared XOR mutable (checked) |
| Dangling pointer prevention | Manual | Manual (UB on use) | Borrow checker + NLL + `'a` | Borrow checker + last-use loans + `from` |
| Returned reference origin | Undocumented or comment | Undocumented | `'a` lifetime parameters | Default (`self` / union of borrowed inputs) or `from NAME` |
| Struct holding borrows | Any `struct` with pointers | Any `struct` with refs/pointers | `struct S<'a> { r: &'a T }` | `ref struct S { r: &T }` (one merged scope) |
| Generic over borrows | Macro / `void*` | Templates (unchecked) | `<T>` admits `&'a U`; `'static` excludes | `<ref T>` admits borrows; plain `T` requires owned (`T: Owned` for bounds) |
| Partial `self` borrow in methods | Pass member pointers manually | Pass member refs manually | Free fn or split struct fields | Inferred in-module; `self: &mut T.{f, &g}` on `pub fn` |
| Arena / disjoint mutability | Manual arena + raw pointers | Manual | `split_at_mut` / `RefCell` / unsafe | `Arena.create`, `SliceMut.split_*_mut`, `SliceMut.from_raw_parts_split` |

## Loan conflict lattice and path-disjointness

At every CFG point, each active loan on a place carries a permission (`Shared` or `Exclusive`) and a liveness mode (`Definite` or `Maybe`). Accesses conflict according to this lattice:

| Existing loan \ Access | Read / `&T` | Write / `&mut T` | Move out | Reassign whole place |
|---|---|---|---|---|
| None | Allowed | Allowed | Allowed | Allowed |
| `Shared` (`&T`) | Allowed | `E0202` | `E0202` | `E0202` |
| `Exclusive` (`&mut T`) | `E0202` | `E0202` | `E0202` | `E0202` |
| `Maybe` `Shared` | Allowed | `E0202` ("may conflict") | `E0202` | `E0202` |
| `Maybe` `Exclusive` | `E0202` ("may conflict") | `E0202` | `E0202` | `E0202` |

- **Path-disjointness:** Two field projections overlap iff one path is a prefix of the other (`s` overlaps `s.a`; `s.a` and `s.b` are disjoint). Array indices are conservative: `&mut a[i]` loans `a` as a whole for borrow checking (use `SliceMut.split_*_mut` for disjoint slices).
- **NLL / last-use loan release:** A loan ends immediately after the last transitive use of any binding holding it—except for types with `drop fn` (or generic `T` / `ref T` that may drop), whose loans extend to scope exit or move.

## Provenance graph, `from` clauses, and `StorePlan`

- **`from` provenance defaults:** Methods and sync interface requirements with a borrowed `self` default to `from self`. Free functions with one borrowed input default to that input; with two or more borrowed inputs they default to the **union** of all borrowed inputs. Writing `from` matching the default emits `W0933`.
- **Multi-source contract:** `from a, b` requires the callee body to return only loans derived from `a` or `b`, and forces callers to keep **both** `a` and `b` loaned until the returned borrow's last use. Field-path narrowing (`from self.text`) accepts exactly one source (`E0204` if combined with a list).
- **`StorePlan` soundness for `<ref T>`:** From a function's signature alone, the compiler builds a `StorePlan` listing, for each `&mut` parameter whose referent is or mentions a `<ref T>` parameter (or an `Fn`-family bound, which implies `ref`), every other parameter that may deliver a `T`. At each call site, stores into a local `&mut` extend the local's loans, while stores through a parameter `&mut` must stay within the loans its referent already holds (`E0204`).
- **Non-`ref` associated projections:** Owned associated projections (such as `P.Api` for plain `type Api;`) cannot hold borrows, so `StorePlan` excludes them as delivery or destination sources for `P`. Async `.Op` projections remain conservative because an operation frame may capture `ref Self`.

## Shared and exclusive references

- `&x` makes a shared reference `&T`: read-only, any number may exist at once.
- `&mut x` makes an exclusive reference `&mut T`: may write, and nothing else may touch `x` while it is live.
  `x` must be a `var`.
- `*r` reads through a reference; `*r = v` and `*r += v` write through a `&mut`. Field access and method calls
  look through references automatically (`r.value`, `r.get()`).

```agni run expect-exit=43
module borrowing::basics;

fn bump(target: &mut i32) {
    *target += 1;
}

fn read(source: &i32): i32 {
    return *source;
}

fn main(): i32 {
    var score = 41;
    bump(&mut score);
    bump(&mut score);
    return read(&score);
}
```

Arguments that are references need the explicit `&` / `&mut`; only a method receiver is borrowed
automatically (chapter 4).

## Loans end at the last use

Taking a reference creates a *loan* on the place. The loan lasts until the reference's last use, not until the
end of the scope, so this is fine:

```agni run expect-exit=42
module borrowing::last_use;

struct Counter {
    value: i32;
}

mut fn Counter.add(amount: i32) {
    self.value += amount;
}

fn Counter.get(): i32 {
    return self.value;
}

fn main(): i32 {
    var counter = Counter { value: 40 };
    let reader = &counter;
    let before = reader.get();
    counter.add(2);
    return counter.get();
}
```

Using the place while a conflicting loan is still live is `E0202`. Here `reader` is read after the write, so
its shared loan is still live at `counter.add(2)`:

```agni expect-error=E0202
module borrowing::conflict;

struct Counter {
    value: i32;
}

mut fn Counter.add(amount: i32) {
    self.value += amount;
}

fn Counter.get(): i32 {
    return self.value;
}

fn main(): i32 {
    var counter = Counter { value: 40 };
    let reader = &counter;
    counter.add(2);
    return reader.get();
}
```

The diagnostic says "conflicts with ... loan at L:C" when the loan is certainly live, "may conflict" when it is
live on only some paths, and carries a `note:` at the loan. Distinct fields of one struct are separate places,
so `&mut s.a` and `&s.b` may coexist.

## A reference may not outlive its source

A reference to a local cannot leave the local's scope. Returning one is `E0204`:

```agni expect-error=E0204
module borrowing::dangling;

fn broken(): &i32 {
    let local = 5;
    return &local;
}

fn main(): i32 {
    return *broken();
}
```

## Borrowed returns and `from`

A function may return a reference into one of its inputs. With one borrowed input (or a borrowed receiver
`self`), the result borrows from it by default. With two or more borrowed inputs and no `from` clause, a
free function defaults to the **union** of all borrowed inputs—keeping all of them borrowed at the call
site. Write `from NAME` to narrow to one input or a subset, and callers keep only those listed inputs
borrowed:

```agni run expect-exit=42
module borrowing::from_input;

struct Inventory {
    selected: i32;
}

fn Inventory.item(): &i32 {
    return &self.selected;
}

mut fn Inventory.edit(): &mut i32 {
    return &mut self.selected;
}

fn choose(first: &i32, second: &i32): &i32 from second {
    return second;
}

fn main(): i32 {
    var inventory = Inventory { selected: 40 };
    let item = inventory.edit();
    *item += 1;
    *inventory.edit() += 1;
    let unused = 0;
    return *choose(&unused, inventory.item());
}
```

- `inventory.edit()` returns `&mut i32` borrowed from `inventory`. The loan ends at `item`'s last use, so the
  second `edit()` call is allowed.
- `from second` is part of the signature: the body may only return something borrowed from `second`.
  Returning `first` is `E0204`.
- Writing a redundant single-source `from self` on a method or `from p` on a function with one borrowed input emits
  `W0933`; omit `from` when it matches the default.

```agni expect-error=E0204
module borrowing::wrong_source;

fn choose(first: &i32, second: &i32): &i32 from second {
    return first;
}

fn main(): i32 {
    let a = 1;
    let b = 2;
    return *choose(&a, &b);
}
```

A result that may come from several inputs lists them all: `from a, b`. The caller keeps every listed
input borrowed while the result lives, and the body may return from any listed input (an unlisted one,
a duplicate or a non-borrowed name is `E0204`, in an interface requirement too). When `from` is omitted,
methods and sync interface requirements with a borrowed receiver default to `self`, while functions and
non-receiver interface requirements with two or more borrowed inputs default to the union of all borrowed
inputs (explicitly listing every borrowed input emits `W0933`; write `from x` or `from p.f` when
narrowing). A list takes whole inputs: a field path (`from p.f`) names one source only, so `from p.f, q` is `E0204`.

```agni run expect-exit=4
module borrowing::two_sources;

struct Item { n: i32; }

fn pick(a: &Item, b: &Item, first: bool): &Item from a, b {
    if (first) {
        return a;
    }
    return b;
}

fn main(): i32 {
    let x = Item { n: 3 };
    let y = Item { n: 4 };
    let r = pick(&x, &y, false);
    return r.n;
}
```

Changing `y` while `r` is still used is `E0202`, even when `r` came from `x`: the signature is the contract.

```agni expect-error=E0202
module borrowing::listed_loans;

fn pick(x: &i32, y: &i32, first: bool): &i32 from x, y {
    if (first) { return x; }
    return y;
}

fn main(): i32 {
    let x = 42;
    var y = 10;
    let r = pick(&x, &y, true);
    y = 0;
    return *r;
}
```

A `&mut` result needs an exclusive input (with `from a, b`, any listed one): `fn A.get(self: &A): &mut i32` is `E0204`. The one exception
is a sealed list in std (spec section 6 "audited APIs"): `Arena.create` and `Arena.try_create` take the
arena by `&` and return `&mut T`. Each result is a fresh place of its own, so several can be mutated
together, and each holds a shared loan on the arena while it is used:

```agni run expect-exit=13
module borrowing::arena;

import std::memory::arena::Arena;
import std::memory::AllocRef;

fn main(): i32 {
    var arena = Arena::new(AllocRef::heap());
    let x = arena.create(1);
    let y = arena.create(2);
    *x += 10;
    *y += *x;
    let total = *y;
    arena.reset();
    return total;
}
```

`create` also takes a value that borrows (a closure env): the result then carries the value's
loans, so the captured places stay borrowed while the result lives. `ArenaList.get(i)` returns a
`&T?` view that carries every loan the list holds, so stored `&Fn` passes run in order and stay
in the list for the next frame (a frame graph):

```agni run expect-exit=42
module borrowing::frames;

import std::memory::arena::Arena;
import std::memory::arena::ArenaList;
import std::memory::AllocRef;

type Step = &Fn(i32): i32;

fn main(): i32 {
    let arena = Arena::new(AllocRef::heap());
    let bias: i32 = 20;
    var steps = ArenaList<Step>::new(&arena);
    let add = arena.create(fn(x: i32): i32 { return x + bias; });
    steps.push(&*add);
    var total: i32 = 2;
    var frame = 0;
    while (frame < 2) {
        var i: usize = 0;
        while (i < steps.len()) {
            if let step = steps.get(i) {
                total = (*step)(total);
            }
            i += 1;
        }
        frame += 1;
    }
    return total;
}
```

Changing `bias` while `steps` is still used is `E0202`; keeping a pass past the block that owns a
captured local is `E0204`.

**Not yet (E0100)** `ArenaList` has no `iter` method. Walk the indices with
`len` and `get` as above.

```agni expect-error=E0100
module borrowing::arena_iterator;

import std::memory::arena::ArenaList;

fn walk(items: &ArenaList<i32>) {
    let it = items.iter();
}
```

Resetting, moving or dropping the arena while a result is still used later is `E0202`; a result kept past
the arena's scope is `E0204`. Users cannot add functions to the list (no annotation exists for it).

```agni expect-error=E0202
module borrowing::arena_reset;

import std::memory::arena::Arena;
import std::memory::AllocRef;

fn main(): i32 {
    var arena = Arena::new(AllocRef::heap());
    let x = arena.create(1);
    arena.reset();
    return *x;
}
```

`ArenaList<ref T>` keeps borrowed values (references, closures behind `&mut FnMut(..)`) in a list whose
block lives in an arena. The list holds a shared loan on the arena, and each `push` adds the pushed
value's loans to the list's own, so every borrow stays valid while the list lives. `pop_front` takes
the values back in push order. Push onto the list as a local (`E0204` through a parameter or a field):

```agni run expect-exit=34
module borrowing::arena_list;

import std::memory::arena::Arena;
import std::memory::arena::ArenaList;
import std::memory::AllocRef;

struct Scene { base: i32; }
struct Pass { log: i32; }
type PassFn = &mut FnMut(&mut Pass);

fn main(): i32 {
    let arena = Arena::new(AllocRef::heap());
    let scene = Scene { base: 3 };
    var p = Pass { log: 0 };
    var passes = ArenaList<PassFn>::new(&arena);
    var geometry = fn(p: &mut Pass) { p.log = p.log * 10 + scene.base; };
    passes.push(&mut geometry);
    var tonemap = fn(p: &mut Pass) { p.log = p.log * 10 + scene.base + 1; };
    passes.push(&mut tonemap);
    while (true) {
        if let f = passes.pop_front() {
            f(&mut p);
        } else {
            break;
        }
    }
    return p.log;
}
```

References cannot be stored in ordinary struct fields or globals. A parameter may be a reference to a value that itself
borrows (`& &u32`, `&Slice<u8>`, `&mut &u32`): the reference carries the inner loans, and a borrow stored
through `&mut` must carry only the loans the referent already holds (`E0204`):

```agni expect-error=E0204
module borrowing::ref_to_ref;

fn put(slot: &mut &u32, value: &u32) {
    *slot = value; // value's loan may end before *slot's referent does
}

fn main() {}
```

A local may hold such a reference too. Each use of `rr`, and each read through it, also uses `r`, so the loans
`r` holds last while `rr` does:

```agni expect-error=E0202
module borrowing::local_ref_to_ref;

ref struct View { at: &i32; }

fn read(v: &View): i32 { return *v.at; }

fn main(): i32 {
    var x: i32 = 1;
    let v = View { at: &x };
    let rv = &v;
    x = 2; // v still holds its loan on x: rv reads through it below
    return read(rv);
}
```

A function can return `&R` when `R` is a named `ref struct` or `ref enum` that holds only shared borrows.
The result and any borrowed field read through it keep all the result's sources live. For example,
`fn keep(v: &View): &View { return v; }` can pass the caller's view back. Returning a reference to a
local view fails with `E0204`, even if the data inside the view lives longer. An arena builder can return
`&Expr from arena` when the arena covers every loan in the tree. Use `&*node` to share the mutable
reference from `arena.create`. Mutable reference results to these records and nested results like
`(&View)?` still report `E0902`.

For a local binding, a reference to a ref struct must also stay at the
top level of the type. Wrapping it in an optional gives `E0902`.

```agni expect-error=E0902
module borrowing::nested_view;

ref struct View { x: &i32; }

fn main() {
    let n = 1;
    let v = View { x: &n };
    let r: (&View)? = &v;
}
```

A function can borrow a `StringView` variable exclusively. The bytes the
view refers to remain read-only.

```agni run expect-exit=42
module borrowing::view_argument;

import std::string::StringView;

fn size(text: &mut StringView): i32 { return text.byte_len() as i32; }

fn main(): i32 {
    var text: StringView = "ok";
    return size(&mut text) + 40;
}
```

## Borrowed structs (`ref struct`)

A plain struct cannot hold a reference (`E0204`). A `ref struct` can: its fields may be `&T`, `&mut T`, views,
`StringView` or other ref structs. The value keeps every loan stored into it, at construction or by a later
field assignment, until its last use:

```agni run expect-exit=42
module borrowing::ref_struct;

ref struct Window {
    data: &i32;
    offset: i32;
}

move fn Window.read(): i32 {
    return *self.data + self.offset;
}

fn main(): i32 {
    var value = 40;
    let window = Window { data: &value, offset: 2 };
    let result = window.read();
    value = 0; // fine: `window` is not used after this
    return result + value;
}
```

Writing `value` while `window` is still used later is `E0202`, like any live loan. A ref struct with only
shared borrows and copyable fields is copyable; a `&mut` field makes it move-only.

A ref struct can be a local, a parameter, a return value or an element of a
local fixed array. A `ref struct` field or a `ref enum` payload can hold it
by value. An ordinary struct or enum cannot store it. The same restriction
applies to a global, an `own Window` handle or a `new Window` allocation
(`E0207`).

```agni expect-error=E0207
module borrowing::ref_struct_storage;

ref struct Window {
    data: &i32;
}

struct Holder {
    window: Window;
}

fn main(): i32 {
    return 0;
}
```

Methods take a ref struct by reference: `self: &mut Tokens` borrows the struct, and the loans it carries stay
live as long as that borrow does. `from self.field` says a result borrows what that field borrows, not the
struct itself, so it outlives the next call:

```agni run expect-exit=5
module borrowing::tokens;

ref struct Tokens {
    text: Slice<u8>;
    pos: usize;
}

mut fn Tokens.next(): Slice<u8>? from self.text {
    if (self.pos >= self.text.len()) {
        return null;
    }
    var end = self.pos;
    while (end < self.text.len() && self.text[end] != 32) {
        end += 1;
    }
    let start = self.pos;
    self.pos = end + 1;
    return self.text[start..end];
}

fn main(): usize {
    let text: u8[6] = [97, 98, 32, 99, 100, 101];
    var tokens = Tokens { text: &text, pos: 0 };
    let first = tokens.next(); // borrows `text`, not `tokens`
    let second = tokens.next();
    var n: usize = 0;
    if let a = first { n += a.len(); }
    if let b = second { n += b.len(); }
    return n;
}
```

Through `&mut self` a borrowed field may take only a value carrying the loans that field already holds: re-slicing
it in place is fine, because the caller's view of the loans never grows. That is the core of a slice iterator:

```agni run expect-exit=6
module borrowing::items;

ref struct Items {
    rest: Slice<u32>;
}

mut fn Items.next(): u32? {
    if (self.rest.len() == 0) {
        return null;
    }
    let first = self.rest[0];
    self.rest = self.rest[1..self.rest.len()]; // same loans
    return first;
}

fn main(): u32 {
    let values: u32[3] = [1, 2, 3];
    var items = Items { rest: &values };
    var sum: u32 = 0;
    while (true) {
        if let v = items.next() { sum += v; } else { break; }
    }
    return sum;
}
```

Any other loan stored through the reference is `E0204`: another parameter (`self.rest = other`), a local's view,
another field's loans (`self.a = self.b`), a fresh reborrow of an exclusive `SliceMut` field
(`self.rest = self.rest[1..n]`), or a whole new value (`*self = w`).

```agni expect-error=E0204
module borrowing::store_other;

ref struct Items {
    rest: Slice<u32>;
}

mut fn Items.reset(other: Slice<u32>) {
    self.rest = other;
}
```

An exclusive view field re-slices by moving out and back in one statement: `self.rest = (move self.rest)[1..n]`.
The moved field is unreadable until the store restores it, so the value names `self` only inside the `move`
(read what you need first: `E0201` otherwise), and a reborrow through the field may not live across it (`E0202`).
A field that needs cleanup is `E0206`.

A field of a `&mut` parameter's referent may also stay moved out across statements, so the view can be split and
one part handed out (an `IterMut`). The hole is unreadable (`E0201`) and `self` as a whole unusable (`E0206`) until
a store of the whole field fills it; the store may carry the moved view or a part split from it, not a reborrow of
the field (`E0204`). Every exit with the hole still open, `return`, `try` or the end, is `E0206`. Any other `move`
through a reference (a local `&mut`, two references deep) stays `E0902`.

```agni run expect-exit=42
module borrowing::items_mut_split;

import std::slice;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

mut fn ItemsMut.next(): &mut u32? from self.rest {
    if (self.rest.len() == 0) {
        return null;
    }
    let s = (move self.rest).split_first_mut(); // a hole in *self
    self.rest = move s.rest; // filled before the exit
    return move s.first;
}

fn main(): u32 {
    var values: u32[2] = [1, 2];
    {
        var items = ItemsMut { rest: &mut values };
        while (true) {
            if let v = items.next() { *v += 20; } else { break; }
        }
    }
    return values[0] + values[1] - 1;
}
```

```agni expect-error=E0206
module borrowing::move_out_exit;

import std::slice;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

mut fn ItemsMut.next(stop: bool): &mut u32? from self.rest {
    let s = (move self.rest).split_first_mut();
    if (stop) {
        return null; // the hole is still open here
    }
    self.rest = move s.rest;
    return move s.first;
}
```

```agni run expect-exit=9
module borrowing::items_mut;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

mut fn ItemsMut.next(): u32? {
    let n = self.rest.len();
    if (n == 0) {
        return null;
    }
    let first = self.rest[0];
    self.rest[0] = 0;
    self.rest = (move self.rest)[1..n]; // moved out, restored by the store
    return first;
}

fn main(): u32 {
    var values: u32[3] = [2, 3, 4];
    var sum: u32 = 0;
    {
        var items = ItemsMut { rest: &mut values };
        while (true) {
            if let v = items.next() { sum += v; } else { break; }
        }
    }
    return sum + values[0];
}
```

```agni expect-error=E0201
module borrowing::move_restore_read;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

mut fn ItemsMut.skip() {
    self.rest = (move self.rest)[1..self.rest.len()];
}
```

Because `next` hands out a part split off the moved view, the item is no longer reachable from `self`, so the
items of different calls never overlap: several live at once. Each still borrows the array the iterator borrows
(writing `values` while one lives is `E0202`).

```agni run expect-exit=42
module borrowing::items_mut_pair;

import std::slice;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

mut fn ItemsMut.next(): &mut u32? from self.rest {
    if (self.rest.len() == 0) {
        return null;
    }
    let s = (move self.rest).split_first_mut();
    self.rest = move s.rest;
    return move s.first;
}

fn main(): u32 {
    var values: u32[2] = [1, 2];
    var items = ItemsMut { rest: &mut values };
    let a = items.next();
    let b = items.next(); // a is still live
    if let x = move a {
        if let y = move b {
            *x += *y + 37; // 40
            *y = 2;
        }
    }
    return values[0] + values[1];
}
```

That is why such a result may not be a borrow of the field: `&mut self.rest[0]` (or a shared `&self.rest[0]`,
also through `&ItemsMut`) stays reachable from `self`, so the next call could hand out the same element. With an
exclusive field, `from self.rest` through a reference takes only the moved view or a part split from it (`E0204`).

```agni expect-error=E0204
module borrowing::items_mut_reborrow;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

mut fn ItemsMut.next(): &mut u32? from self.rest {
    if (self.rest.len() == 0) {
        return null;
    }
    return &mut self.rest[0];
}
```

A field reached through `&Window` is read-only even when it is `&mut` (`E0104`).
A `StringView` field carries the loans of the text it views, like a `Slice<u8>`
field. An array of ref structs keeps the loans of its elements.

```agni run expect-exit=42
module borrowing::view_array;

ref struct View { n: &i32; }

fn main(): i32 {
    let n = 42;
    let views: View[1] = [View { n: &n }];
    return *views[0].n;
}
```

A ref struct with a destructor uses its loans when it is dropped, so they last to the end of its scope (or to
a `return` / `break` that leaves it), not to its last use. Moving the value out ends them. The same holds for
an `if let` binding (to the end of its body), a `match` arm binding (to the end of the arm), a loop's init
binding (to the loop's exit), a `[move g]` closure capture (with the closure) and a call temporary such as
`make(&buf).len()` (to the end of the enclosing block). In a generic body a
value that may run a destructor in some instance (a `ref T` value, a ref struct over `T`) counts too:

```agni expect-error=E0202
module borrowing::dropck;

struct Buf {
    n: u32;
}

ref struct Guard {
    b: &Buf;
}

drop fn Guard(self: &mut Guard) {
    let seen = self.b.n;
}

fn main() {
    var buf = Buf { n: 1 };
    let guard = Guard { b: &buf };
    buf.n = 2; // guard's destructor still reads buf at the end of main
}
```

Moving a value while a loan on it is live is `E0202` whatever its type. In a generic body that includes a
plain `T`, since an instance may give it a destructor:

```agni expect-error=E0202
module borrowing::move_generic;

fn sink<T>(t: T) {
}

fn look<T>(r: &T): i32 {
    return 1;
}

fn d<T>(t: T): i32 {
    let r = &t;
    sink(move t); // r still reads t below
    return look(r);
}

fn main() {
}
```

### Borrowed type arguments: `<ref T>`

A plain type parameter `T` never holds a borrow: `id(&a)` with `fn id<T>(x: T): T` is `E0213`, and the message
says to declare `<ref T>`. A `ref` parameter admits references, views, ref structs and ref enums.
Its values follow the [ref struct storage rules](#borrowed-structs-ref-struct).
They move because a `&mut` may hide inside. A result typed `T` borrows from the `T` inputs
like any returned borrow. For generic wrappers such as `ref struct Wrap<ref T> { t: T; }`,
`Wrap<u32>` stays owned while `Wrap<&u32>` carries its instance's loans; an explicit-`ref` template
keeps all concrete instances borrowed whenever it holds any raw-pointer field (such as
`ref struct MixedView<ref T> { p: u8*; x: T; }`) or stores no `<ref>` parameter by value (such as
`ErasedOp<T>`).

```agni run expect-exit=42
module borrowing::ref_param;

ref struct Wrap<ref T> {
    t: T;
}

fn id<ref T>(x: T): T {
    return move x;
}

fn main(): u32 {
    let a: u32 = 40;
    var m: u32 = 1;
    let r = id(&a);
    let q = id(&mut m);
    *q += 1;
    let w = Wrap<&u32> { t: r };
    return *w.t + m;
}
```

```agni expect-error=E0213
module borrowing::plain_param;

fn id<T>(x: T): T {
    return move x;
}

fn main(): i32 {
    let a: u32 = 3;
    let r = id(&a);
    return (*r) as i32;
}
```

`memory::replace` and `memory::swap` are `<ref T>`. Any function with a `ref` type parameter `T` and a
`d: &mut T` parameter may store the `T`s it receives into `*d`, so for a `T` that borrows each call is
checked as that store (`*dest = value`): a local `dest` takes `value`'s loans, like an assignment, while
through a parameter's reference `value` may carry only loans `*dest` already holds (`null` takes an item
out). The old value holds the loans `*dest` held:

```agni run expect-exit=42
module borrowing::replace_ref;

import std::memory;

ref struct It {
    rest: &u32;
}

ref struct Holder {
    it: It?;
}

mut fn Holder.take(): It? from self.it {
    let old = memory::replace(&mut self.it, null);
    return move old;
}

fn main(): u32 {
    let a: u32 = 42;
    var h = Holder { it: It { rest: &a } };
    if let it = h.take() {
        return *it.rest;
    }
    return 1;
}
```

A local takes the new loans, so it must not outlive them:

```agni run expect-exit=42
module borrowing::swap_views;

import std::memory;

fn main(): u32 {
    let a: u32 = 30;
    let b: u32 = 12;
    var r = &a;
    var s = &b;
    memory::swap(&mut r, &mut s);
    let old = memory::replace(&mut r, &a);
    return *r + *old;
}
```

```agni expect-error=E0204
module borrowing::replace_new_loan;

import std::memory;

ref struct It {
    rest: &u32;
}

fn main(): i32 {
    let a: u32 = 30;
    var it = It { rest: &a };
    {
        let b: u32 = 12;
        let old = memory::replace(&mut it, It { rest: &b });
    }
    return (*it.rest) as i32;
}
```

### Borrowing associated types: `ref type`

An interface's associated type is owned unless it says `ref type`. Only then may a conformance give it a
borrowed type, and a method result typed `Self.Item` must come from the loans the value already holds
(`from self.s`), never from the `&mut self` borrow itself, so items outlive the `next` call:

```agni run expect-exit=6
module borrowing::ref_type;

interface Iter {
    ref type Item;
    mut fn next(): Self::Item?;
}

ref struct Items: Iter {
    s: Slice<u32>;
    at: usize;
}

type Items::Item = &u32;

mut fn Items.next(): &u32? from self.s {
    if (self.at >= self.s.len()) {
        return null;
    }
    self.at += 1;
    return &self.s[self.at - 1];
}

fn main(): u32 {
    let a: u32[3] = [1, 2, 3];
    var it = Items { s: a[0..3], at: 0 };
    var sum: u32 = 0;
    while (true) {
        if let x = it.next() {
            sum += *x;
        } else {
            break;
        }
    }
    return sum;
}
```

A plain `type Item;` given `&u32` is `E0204` ("declare `ref type Item;`"), and so is a lending `next` that
returns from `self` instead of a field.

A generic body sees the same rule: `it.next()` on a `<ref I: Iter>` gives an `I.Item` that lies in the loans `it`
holds, not in the `&mut it` borrow, so it may be returned with the default `from it`. Two items alive at once stay
`E0202` there: the body does not know whether `I.Item` is `&mut` (a `next` that reborrows the same `&mut u32` twice
would alias).

```agni run expect-exit=3
module borrowing::ref_type_generic;

interface Iter {
    ref type Item;
    mut fn next(): Self::Item?;
}

ref struct Items: Iter {
    s: Slice<u32>;
    at: usize;
}

type Items::Item = &u32;

mut fn Items.next(): &u32? from self.s {
    if (self.at >= self.s.len()) {
        return null;
    }
    self.at += 1;
    return &self.s[self.at - 1];
}

fn first<ref I: Iter>(var it: I): I::Item? {
    return it.next();
}

fn main(): u32 {
    let a: u32[2] = [3, 4];
    if let x = first(Items { s: a[0..2], at: 0 }) {
        let v: u32 = *x;
        return v;
    }
    return 0;
}
```

An element of an array of noncopyable values is borrowed like a field: `&a[i]` is a loan on `a`, and
`&mut a[i]` an exclusive one. Moving it out (`move a[i]`) is `E0206` (chapter 11).

## Borrowed enums (`ref enum`)

A plain enum payload cannot hold a reference either (`E0204`, with the hint "declare `ref enum`"). A `ref enum`
is the tagged-union form of a ref struct: each payload may borrow, and the value keeps the loans of the variant
it holds. A `match` by value moves them into the bindings:

```agni run expect-exit=42
module borrowing::ref_enum;

ref enum Pick {
    none,
    one { r: &i32 },
}

fn pick(x: &i32, take: bool): Pick {
    if (take) {
        return Pick::one { r: x };
    }
    return Pick::none;
}

fn main(): i32 {
    var value = 42;
    let p = pick(&value, true);
    var result = 0;
    match p {
        .one { r } => { result = *r; },
        .none => {},
    }
    value = 0; // fine: `p` and `r` are not used after this
    return result + value;
}
```

The [ref struct storage rules](#borrowed-structs-ref-struct) apply to ref enums too.
Here a local array holds a ref enum whose payload contains a ref struct.

```agni run expect-exit=42
module borrowing::borrowed_payload;

ref struct Window { data: &i32; }
ref enum Holder { some { window: Window }, }

fn main(): i32 {
    let n = 42;
    let h = Holder::some { window: Window { data: &n } };
    let items: Holder[1] = [h];
    return match items[0] {
        .some { window } => *window.data,
    };
}
```

Removing `ref` from the enum makes the payload invalid.

```agni expect-error=E0207
module borrowing::ordinary_payload;

ref struct Window { data: &i32; }
enum Holder { some { window: Window }, }
```

Writing `value` while `p` is used later gives `E0202`.

```agni expect-error=E0202
module borrowing::ref_enum_live;

ref enum Pick {
    none,
    one { r: &i32 },
}

fn main(): i32 {
    var value = 42;
    let p = Pick::one { r: &value };
    value = 0;
    match p {
        .one { r } => { return *r; },
        .none => { return 0; },
    }
}
```

`linear enum` and `linear ref enum` declare an enum that must be consumed (chapter 5): a by-value `match`
whose arms each consume their linear bindings ends it.

## Field-scoped receivers (`.{...}`)

When a method on a value struct takes `self: &T` or `self: &mut T`, borrowing the whole struct can reject
calls where a caller already holds a reference to an unrelated field. Within the defining module, Agni
automatically tracks which fields of `self` a method reads or mutates so disjoint calls compile without
extra syntax.

Across module boundaries, callers only rely on the signature. On a `pub fn`, you can publish a
field-scoped contract directly on `self`:

- `self: &mut World.{events, &velocities}` means the method mutates `self.events` and only reads
  `self.velocities`. Callers may hold `&mut world.bodies` live across the call.
- `self: &World.{}` means the method touches none of `self`'s fields.
- Inside `&mut T.{...}`, bare `f` (or `mut f`) grants exclusive access and `&f` grants shared access.
  On `&T.{...}`, writing `mut f` is `E0201`. Accessing an unlisted field or whole `self` inside the
  method body is `E0201`.
- Writing a `pub fn` view wider than the method body actually uses triggers lint warning `W0929`.

```agni run expect-exit=42
module borrowing::field_scoped;

struct World {
    events: i32;
    velocities: i32;
}

pub fn World.emit(self: &mut World.{events}, delta: i32) {
    self.events += delta;
}

fn main(): i32 {
    var world = World { events: 40, velocities: 2 };
    let v = &mut world.velocities;
    world.emit(*v); // only borrows `world.events`, leaving `v` valid
    return world.events;
}
```

## Two-phase reborrows

Passing an existing `&mut` reference or calling an `&mut self` method can evaluate later arguments that
read the same place before the mutation activates—a *two-phase reborrow*:

```agni run expect-exit=42
module borrowing::two_phase;

import std::collection::ArrayList;

struct State {
    count: i32;
}

fn bump(s: &mut State, delta: i32) {
    s.count += delta;
}

fn apply(r: &mut State) {
    bump(r, r.count); // `r` is reborrowed in two phases: `r.count` reads before `bump` runs
}

fn main(): i32 {
    var state = State { count: 20 };
    apply(&mut state);
    var list = ArrayList<i32>::new();
    list.push(2);
    list.push(list.len() as i32); // autoref receiver also reserves two-phase access
    return state.count + list[0];
}
```

Note the sharp edge: writing an explicit `&mut state` directly in a free-function call while another
argument reads `state` (`bump(&mut state, state.count)`) is **not** a two-phase reborrow—the explicit
`&mut state` activates immediately and triggers `E0202`. Bind `let r = &mut state;` or read `state.count`
into a `let` beforehand.

## Counter-Intuitive Behavior & Watch-Outs

- **Possible loan conflicts across branches (`E0202` "access may conflict"):** If a variable is borrowed on
  only one branch of an `if` / `match` and reassigned on another, the checker conservatively assumes the
  loan may still be live after the merge:

```agni expect-error=E0202
module borrowing::may_conflict;

fn main(): i32 {
    var x = 1;
    var y = 2;
    var r = &y;
    if (y == 3) {
        r = &x;
    }
    x = 10; // E0202: `x` may still be borrowed by `r`
    return *r;
}
```

- **Omitting `from` on 2+ borrowed inputs locks *every* borrowed input:** Under the union default, `fn pick(a: &i32, b: &i32, first: bool): &i32` compiles without `from`, but its callers must keep *both* `a` and `b` unchanged while the returned reference lives. Writing an explicit `from a, b` that merely repeats all borrowed inputs triggers lint `W0933`; only write `from` to narrow (`from a` or `from self.field`).
- **Explicit `&mut x` vs. reborrow `r`:** Calling `bump(r, r.count)` where `r: &mut T` and `list.push(list.len())` (autoref) both use two-phase reborrows and succeed, whereas `bump(&mut state, state.count)` activates the `&mut` immediately and fails with `E0202`.
- **`ref struct` merges all fields' loans into one scope:** Storing `&a` and `&b` into the same `ref struct` ties both owners together—even after you finish reading the field holding `&a`, mutating `a` stays `E0202` until the last use of the whole `ref struct`.
- **`ref struct` restrictions (`E0207`):** A `ref struct` cannot be a `c struct`, cannot contain a field referencing another `ref struct` (`&OtherView`) or itself, and cannot be placed in `new`, `static`, globals, `Shared<T>`, `ArrayList<T>`, or ordinary `struct`/`enum` definitions.
- **Generic `struct Wrap<ref T>` vs. plain `T`:** A generic wrapper over `<ref T>` stays owned when instantiated with an owned type (`Wrap<u32>` can go inside a plain `struct`), whereas a plain generic parameter `<T>` rejects borrowed arguments like `&x` with `E0213`. Bounds that require non-borrowed ownership use `T: Owned`.
- **Nested references hit analysis limits (`E0902`):** Patterns such as `(&View)?`, `(&View)[1]`, returning `&mut View`, or moving through two levels of `&mut` references cannot track loan identity precisely and report `E0902`. Keep references at the top level of bindings and return values, or name the owner locally.
- **Borrowing an `own T` vs. borrowing its payload:** Taking `&owner` when `&T` is expected coerces to borrow the payload `T`, while `let r = &owner;` with no expected type borrows `&(own T)`. Write `&*owner` to borrow the payload explicitly.

| Code | Meaning |
|---|---|
| `E0202` | Access or move conflicts (or may conflict) with a live shared or exclusive loan |
| `E0204` | Dangling reference, `from` contract violation, or invalid borrowed store (`StorePlan` / `&mut` field) |
| `E0207` | Borrowed type (`&T`, view, `ref struct`, `ref enum`) placed in ordinary struct/enum, `own`, `new`, or global; `ref struct` with C layout or self/ref-struct reference |
| `E0212` | Ambiguous returned borrow in the diagnostic index (resolved by union default on multi-input free functions) |
| `E0213` | Borrowed argument passed to a non-`ref` generic parameter (declare `<ref T>`) |
| `E0902` | Analysis limit on nested references (e.g. `(&View)?`, `(&View)[1]`, returning `&mut View`, or moving through nested `&mut`) |
| `W0929` | Lint: `pub fn` field-scoped receiver view `.{...}` wider than body usage |
| `W0933` | Lint: redundant `from` clause matching the default borrowed source |
