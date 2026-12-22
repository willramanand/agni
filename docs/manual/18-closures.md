# Functions as values: `fn(A): R` and closures

A function pointer `fn(A, B): R` is a one-pointer, copyable value that calls a function with that
signature. Named functions and non-capturing closure literals can become
function pointers. A closure can also borrow or move values from its
surroundings. Use `Fn`, `FnMut` and `FnOnce` bounds to accept closures in
generic code, or an owned callback such as `own Fn(i32): i32` to store one.

## Mental Model

Under the hood, every closure literal `fn [captures](params): R { body }` compiles to **two ordinary Agni constructs**:

1. **A compiler-generated environment struct** (`$env`) containing one field for each outer variable the closure body uses:
   - By default, outer variables are captured **by borrow**: `&x` if the body only reads `x`, or `&mut x` if the body mutates `x` (assigns it, takes `&mut x`, or calls a `&mut self` method). That makes the environment a `ref struct` tied to the caller's stack frame.
   - Listing `[move x]` (or moving an owned value inside the body) moves or copies `x` **by value** into the environment struct instead. If *every* capture is moved/copied, the environment holds no loans and becomes an ordinary non-`ref` struct.
   - If the closure captures **nothing**, there is no environment struct at all, so the literal is just a plain `fn(A): R` code pointer (`Copy`, one machine word).
2. **A generated function** whose hidden first parameter receives that environment:
   - **`Fn`**: takes `&Env` (shared, read-only; callable through `let`).
   - **`FnMut`**: takes `&mut Env` (exclusive; mutates captures and requires `var` at the call site).
   - **`FnOnce`**: takes `Env` by value (consumes owned captures when called; callable at most once).

Heap-boxing with `new fn [move x](...)` allocates that environment struct on the heap and pairs it with a vtable (`{env, vtable}`) as `own Fn` / `own FnMut` / `own FnOnce` so the callback can outlive the frame where it was created.

## Why This Design

- **Per-variable `[move x]` instead of C++ `[=]`/`[&]` or Rust all-or-nothing `move ||`**: C++ `[=]` silently copies pointers or large values, while `[&]` makes dangling stack references easy to write. Rust's `move ||` forces *every* captured name to move, requiring extra `let copy = x.clone();` bindings before the closure when only one value should move and another should borrow. Agni lets you mix borrows and explicit moves in one list (`fn [move job](i32) => job.id + bonus`), while still inferring moves when a closure consumes an owned local (`finish(move a)`) and inferring copies for unmutated `Copy` values inside `new fn`.
- **Explicit `new fn` for heap allocation**: Generic bounds (`F: Fn`) and borrowed callbacks (`&Fn`) execute with zero heap allocations. Requiring `new fn` to create a storable `own Fn` makes heap allocation visible at the call site—while capture-free functions and literals coerce to `own Fn` with a `null` environment and zero allocation.
- **`Fn` / `FnMut` / `FnOnce` as compiler-known interfaces**: Separating shared (`Fn`), exclusive (`FnMut`), and consuming (`FnOnce`) calls integrates closures directly with borrow checking and `var` vs `let` mutability, preventing aliased mutation inside callbacks at compile time.

## Coming from C / C++ / Rust

| Concept | C / C++ | Rust | Agni |
|---|---|---|---|
| Stateless callback | Function pointer `R (*)(A)` / captureless lambda `[](){}` | `fn(A) -> R` | `fn(A): R` (or capture-free `fn(A): R => ...`) |
| Default capture mode | C++: explicit `[&]`, `[=]`, `[x, &y]` (no borrow checker) | By borrow (`&`/`&mut`/`move` inferred per use) | By borrow (`&`/`&mut`), with `[move x]` per binding |
| Move-capture syntax | C++14 init-capture `[x = std::move(x)]` | `move \|\| ...` (moves *all* captures) | `fn [move x](...)` (per binding; inferred on move-out) |
| Generic static callback | Template `template<typename F>` | `F: Fn(A) -> R` / `FnMut` / `FnOnce` | `<F: Fn(A): R>(f: F)` / `(var f: F)` for `FnMut` |
| Borrowed type-erased callback | `std::function_ref` (C++26) | `&dyn Fn(A) -> R` / `&mut dyn FnMut` | `&Fn(A): R` / `&mut FnMut(A): R` |
| Owned heap-boxed callback | `std::function<R(A)>` / `std::move_only_function` | `Box<dyn FnOnce(A) -> R>` | `new fn [move ...]` -> `own Fn` / `own FnMut` / `own FnOnce` |

## Choosing a callback form

Pick the narrowest callable representation that matches lifetime, mutation, and storage needs:

| Use case | Parameter / field type | Captures / allocation | Call semantics | Ownership & cleanup rule |
|---|---|---|---|---|
| Stateless hook / C FFI | `fn(A): R` / `extern C fn(A): R` | None (1 code pointer, `Copy`) | Direct / C ABI | No env; copyable everywhere |
| Generic inline callback (read-only) | `<F: Fn(A): R>(f: F)` | Shared `&x` (or `move` copyables) | Monomorphized static dispatch | Caller retains env; callable many times |
| Generic inline callback (mutating) | `<F: FnMut(A): R>(var f: F)` | Shared `&x` or exclusive `&mut x` | Monomorphized static dispatch | Mutates captured state in caller scope |
| Generic inline one-shot consumer | `<F: FnOnce(A): R>(f: F)` | `[move owned]` or borrows | Consumes `f` on call (`move f`) | Uncalled `FnOnce` still drops its moved captures once |
| Borrowed erased callback (non-stored) | `f: &Fn(A): R` / `f: &mut FnMut(A): R` | Borrowed caller closure env | Dynamic `{env, vtable}` (no heap alloc) | Borrows closure while ref lives (`E0202`) |
| Stored / boxed callback | `own Fn(A): R` / `own FnMut` / `own FnOnce` | `new fn [move ..]` (heap boxed, all owned) | Dynamic `{env, vtable}` | Owned heap env freed on drop even if never called |
| Cross-thread detached task | `F: FnOnce(): R + Transfer` | All captures `Transfer`, owned (`move`) | Moved to spawned thread | Joined thread drops captures on completion; detached process end skips |
| Scoped thread borrow | `F: FnOnce(): R + Transfer` inside `thread::scope` | `&` / `&mut` to `Share`/`Transfer` locals | Runs within `thread::scope` | Joined before `scope` returns; loans end at join |

## Function pointer types

`fn(i32): i32` takes an `i32` and returns one; `fn(&mut World)` returns nothing. A named,
non-generic function used as a value has its exact pointer type, so it coerces where that type is
expected. Call a pointer held in a local or parameter as `f(x)`, one in a field as `s.f(x)` or
`(s.f)(x)` and one in an array as `t[i](x)`. A field and a method of one type never share a name
(`E0101`), so `s.f(x)` is never ambiguous: it calls the method `f` when there is one, else the
field. A field that is not a function pointer (an optional one included: unwrap it first) is
`E0102`.

A `?`, `[N]` or `*` suffix after the type belongs to the result (`fn(): i32[2]` returns an array).
Parenthesize to apply it to the pointer: an array of pointers is `(fn(i32): i32)[4]`, and
`fn(&mut World)[4]` without the parentheses is `E0003` (D743).

```agni run expect-exit=12
module closures::table;

struct Op {
    f: fn(i32, i32): i32;
}

fn add(a: i32, b: i32): i32 {
    return a + b;
}

fn mul(a: i32, b: i32): i32 {
    return a * b;
}

fn main(): i32 {
    let table: (fn(i32, i32): i32)[2] = [add, mul];
    let op = Op { f: add };
    return table[1](2, 3) + op.f(4, 2);
}
```

## Closure literals

`fn(parameters): R { body }` is a function written where it is used; `fn(parameters): R =>
expression` is the same as `{ return expression; }`. Neither form implicitly returns the last
expression of a block. A literal that names nothing from its surroundings is a plain function
pointer: pass it, store it in a field or an array, or bind it to a local.

For an expression body or immediately expected callable type (`fn(A): R`, `own Fn(...)`, or a `F: Fn(...)` generic bound), the compiler infers missing parameter types and expression return types from context (`let inc: fn(i32): i32 = fn(x) => x + 1;`). When there is no immediate expected type, annotate parameter types (and block return types).

```agni run expect-exit=42
module closures::inferred_and_zero_alloc;

fn add1(x: i32): i32 => x + 1;

fn main(): i32 {
    let f: own Fn(i32): i32 = fn(x) => x * 2;
    let g: own FnOnce(i32): i32 = add1;
    return f(20) + g(1);
}
```

```agni run expect-exit=30
module closures::literals;

fn apply(f: fn(i32): i32, x: i32): i32 {
    return f(x);
}

fn main(): i32 {
    let twice = fn(v: i32) => v * 2;
    let square = fn(v: i32): i32 {
        let n = v * v;
        return n;
    };
    return apply(twice, 3) + apply(square, 4) + apply(fn(v: i32): i32 => v - 2, 10);
}
```

Parenthesize a closure literal to call it immediately.

```agni run expect-exit=42
module closures::immediate;

fn main(): i32 {
    return (fn(x: i32): i32 => x + 2)(40);
}
```

**Not yet (E0003)** A closure cannot declare its own type parameters.
Use a named generic function.

```agni expect-error=E0003
module closures::type_parameter;

fn main() {
    let f = fn<T>(n: T): T => n;
}
```

## Borrowing closures

A literal that uses a parameter or local of the function around it captures it by borrow: the
closure is an anonymous `ref struct` whose fields are `&x` (the body only reads x) or `&mut x`
(the body assigns x, takes `&mut x`, or calls a `self: &mut` method on it). A closure that reads
only is `Fn` and can be called through a `let`; one that mutates is `FnMut` and needs a `var`
(calling it takes `&mut` of the closure, `E0104` otherwise). Its loans last until its last call,
like any ref struct ([chapter 6](06-borrowing.md)): touching a mutably captured variable while the
closure is still used later is `E0202`.

```agni run expect-exit=42
module closures::borrowing;

fn main(): i32 {
    let base = 10;
    let add = fn(v: i32): i32 => base + v;
    var total = 0;
    var bump = fn(v: i32) { total = total + v; };
    bump(add(1));
    bump(add(9));
    return total + 12;
}
```

A capturing closure never becomes a `fn(A): R` pointer (it carries borrows): `E0423`.

```agni expect-error=E0423
module closures::capture;

fn adder(k: i32): fn(i32): i32 {
    return fn(x: i32): i32 => x + k;
}

fn main(): i32 {
    return 0;
}
```

## Closure bounds

A generic fn takes any closure through a bound `F: Fn(A): R` (calls through `&f`) or
`F: FnMut(A): R` (calls through `&mut f`, so the parameter is `var f: F`). Each closure type gets
its own instance and the call inside is a direct call of the closure's fn (static dispatch; it can
inline). A `fn(A): R` pointer, a named fn or a non-capturing literal meets the bound too. The
bound's signature may name the fn's other type parameters (`F: Fn(T): T`).

If a callback can fail, write `F: FnMut(i32): void fails E`. This means the
same thing as `F: FnMut(i32): Result<void, E>`. The same spelling works for
borrowed callbacks such as `&mut FnMut(i32): void fails E`, owned callbacks
and function pointers. Include `: void` when success carries no value.

When a function returns another function, put parentheses around the returned
function's type to give it its own error type. In `fn make(): fn(): i32 fails E`
only `make` can fail. In `fn make(): (fn(): i32 fails E) fails Other`, `make`
can fail with `Other` and the function it returns can fail with `E`.

```agni run expect-exit=42
module closures::bounds;

fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn repeat<F: FnMut()>(var f: F, n: i32) {
    var i = 0;
    while (i < n) {
        f();
        i += 1;
    }
}

fn main(): i32 {
    let base = 30;
    var count = 0;
    var tick = fn() { count += 1; };
    repeat(move tick, 2);
    return apply(fn(v: i32): i32 => v + base, count) + 10;
}
```

The closure keeps its loans for the whole call (`E0202` when a captured variable is mutated
meanwhile). A closure type parameter may only be a whole parameter type (`F`, `&F`, `&mut F`):
returning it or putting it inside another type is `E0204`, so it never outlives the call. A
closure whose signature or Fn-ness does not match is `E0414` (an `FnMut` closure does not meet
`Fn`).

```agni expect-error=E0204
module closures::escape;

fn keep<F: Fn(): i32>(f: F): F {
    return f;
}

fn main(): i32 {
    return 0;
}
```

A bounded closure may also come in by reference: `f: &F` calls it for `Fn`, `f: &mut F` for
`FnMut` (`E0423` when an `FnMut` is called through `&F`).

An `Fn..` bound implies `ref` (a closure may borrow its captures, see `<ref T>` in
[6](06-borrowing.md)), so F's loans are tracked like any `ref T` value: it may pass to a
`<ref T>` fn or sit in a `ref struct` local, and a closure inside the generic fn captures `f`
by reference (two exclusive reborrows of an `FnMut` at once are `E0202`):

```agni run expect-exit=42
module closures::bound_ref;

fn look<G: Fn(): i32>(a: &G, b: &G): i32 { return a() + b(); }

fn shared<F: Fn(): i32>(f: F): i32 {
    let g = fn(): i32 => look(&f, &f);
    return g() + f();
}

fn main(): i32 {
    let k = 14;
    return shared(fn(): i32 => k);
}
```

`F: FnOnce(A): R` takes any closure, also one that moves a capture out (`Fn` implies `FnMut`
implies `FnOnce`), and any `fn(A): R`. The call `f(x)` takes `f` by value, so a second call is
`E0201`; an `FnOnce` cannot be called through `&F` (`E0423`), and an `FnOnce`-bounded parameter
does not meet an `Fn` / `FnMut` bound (`E0414`). Each capture is dropped once: by the consuming
call for an `FnOnce` closure, at the end of the generic fn for an `Fn` / `FnMut` one.

```agni run expect-exit=42
module closures::once_bound;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

fn finish(j: Job): i32 { return j.id; }

fn run<F: FnOnce(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn main(): i32 {
    let a = Job { id: 30 };
    let once = fn [move a](k: i32): i32 => finish(move a) + k;
    let b = Job { id: 1 };
    let reads = fn [move b](k: i32): i32 => b.id + k;
    return run(move once, 2) + run(move reads, 9);
}
```

## Closures in generic fns

A closure written inside a generic fn may capture its parameters and locals, also values of a
type parameter, and may name the type parameters in its signature (`fn(): T => x`). It is
generic over the enclosing fn's parameters: each instance of the fn gets its own closure fn and
env, so a call is direct and a bound `F: Fn(A): R` or an `&Fn(A): R` takes it as usual. Capture
rules are those of any closure: an unbounded `T` is move-only, so read a captured `T` through a
`T: Copy` bound or move it in with `[move x]`.

```agni run expect-exit=42
module closures::generic;

fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn pick<T: Copy>(x: T, y: T, first: bool): T {
    let f = fn(): T {
        if (first) {
            return x;
        }
        return y;
    };
    return f();
}

fn scaled<T>(tag: T, k: i32): i32 {
    let f = fn(v: i32): i32 => v * k;
    return apply(f, 6);
}

fn main(): i32 {
    return pick(scaled(true, 5), 0, true) + pick(1, 12, false);
}
```

A non-capturing closure can use the enclosing function's type parameter.
Each instance gets a function pointer with the corresponding signature.
Use `id<i32>` to take the address of the integer instance.

```agni run expect-exit=42
module closures::instance;

fn id<T>(x: T): T {
    let f: fn(T): T = fn(y: T): T => y;
    return f(move x);
}

fn main(): i32 {
    let f: fn(i32): i32 = id<i32>;
    return f(42);
}
```

**Not yet (E0901)** A bare generic function name cannot become a pointer.
Select the instance explicitly as above.

```agni expect-error=E0901
module closures::bare_generic;

fn id<T>(x: T): T { return x; }
fn main() { let f = id; }
```

A generic function's closure can also be boxed as `own Fn(..)`. Each
instance builds its own vtable. A closure that calls a captured `FnMut`
parameter needs a `var` binding (`E0104` otherwise). Move an `FnOnce`
parameter into the closure with `fn [move f]`.

```agni run expect-exit=42
module closures::captured_bound;

fn twice<F: FnMut(): i32>(f: F): i32 {
    var both = fn [move f](): i32 => f() + f();
    return both();
}

fn main(): i32 {
    var n = 18;
    return twice(fn(): i32 { n += 2; return n; });
}
```

## Closure references

`Fn`, `FnMut` and `FnOnce` are interfaces, so `&Fn(A): R` and `&mut FnMut(A): R` are no new
concept: they are `&I` from [chapter 4](04-structs-methods.md#interface-references) for a call
interface. A closure conforms by its body, a `fn(A): R` pointer conforms to `Fn(A): R`. The
reference erases the type: one function takes anything conforming to that signature through a fat
reference {env, vtable} and calls it through the vtable (dynamic dispatch). Write `&c` (or `&mut c`
for an `FnMut`) to make one;
the closure stays borrowed while the reference lives (`E0202`). A closure reads its shared-borrow
captures as they are: a method's `self: &S`, a slice, a `&T` or a `&Fn` parameter.

```agni run expect-exit=42
module closures::references;

fn run(f: &Fn(i32): i32): i32 {
    return f(1) + f(2);
}

fn feed(f: &mut FnMut(i32)) {
    f(10);
}

fn scale(xs: Slice<i32>, k: &i32): i32 {
    let at = fn(i: usize): i32 => xs[i] * *k;
    return at(0) + at(1);
}

fn main(): i32 {
    let base = 5;
    let add = fn(v: i32): i32 => base + v;
    var total = 0;
    var bump = fn(v: i32) { total = total + v; };
    feed(&mut bump);
    let xs: i32[2] = [1, 1];
    return run(&add) + total + scale(&xs, &base) + 9;
}
```

A `&Fn(A): R` also meets an `F: Fn(A): R` or `FnMut(A): R` bound (a `&mut FnMut(A): R` meets
`FnMut`), so a type-erased closure can go on into a generic helper. That instance calls through
the vtable. A shared `&FnMut` lacks exclusive access to the captures. It cannot be called directly
or passed as a callable to a generic helper, even one that calls it only once.

```agni run expect-exit=42
module closures::erased_bound;

fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn erased(f: &Fn(i32): i32): i32 {
    return apply(f, 1) + apply(f, 2);
}

fn main(): i32 {
    let k = 18;
    let add = fn(v: i32): i32 => v + k;
    return erased(&add) + 3;
}
```

An `FnMut` closure does not become `&Fn` (`E0423`), nor does a value that conforms to no call
interface (an integer, a struct).

```agni expect-error=E0423
module closures::fnmut_ref;

fn main(): i32 {
    var t = 0;
    var b = fn() { t += 1; };
    let r: &Fn() = &b;
    return 0;
}
```

## Capturing `&mut` borrows

A closure can capture a `&mut T` binding such as a method's `self: &mut S`. When the body only
reads through it, the closure holds a shared reborrow (`Fn`); when it writes through it (`*p = v`,
`self.n = v`, a `self: &mut` method) it holds the exclusive reborrow and is an `FnMut`. Either way
the original reference is borrowed while the closure lives (`E0202`). A closure nested in another
closure captures that closure's own parameters and locals, and names from further out too: the
enclosing closure then captures them as well, and the inner one borrows through it (a write makes
both `FnMut`).

```agni run expect-exit=42
module closures::mut_capture;

struct Counter { n: i32; }

mut fn Counter.add_twice(v: i32): i32 {
    let peek = fn(): i32 => self.n;
    let before = peek();
    var add = fn() { self.n = self.n + v; };
    add();
    add();
    return before + self.n;
}

fn main(): i32 {
    var c = Counter { n: 1 };
    let base = 1;
    let scale = fn(k: i32): i32 {
        let twice = fn(x: i32): i32 => x * k + base;
        return twice(2);
    };
    return c.add_twice(10) + scale(10) - base;
}
```

## Move captures

`fn [move x, move y](..)` moves each listed binding into the closure (a copyable one is copied).
The closure owns each captured value and drops any it still holds when the closure is dropped.
Using `x` after the closure took it is `E0201`. A
closure whose captures are all moved borrows nothing, so it is an ordinary struct rather than a
ref struct. Unlisted names still borrow unless the body itself consumes an owned local (such as
`finish(move x)` or calling a captured `own FnOnce`), in which case the compiler infers `[move x]`
and marks the closure `FnOnce` automatically. A body that moves an owned capture out (`move x`) makes
the closure `FnOnce`: the call takes the closure by value, so a second call is `E0201`, and it is
neither an `Fn` / `FnMut` bound argument (`E0414`, an `FnOnce` bound takes it) nor a `&Fn`
(`E0423`); moving a copyable capture out copies it, so only noncopyable ones make `FnOnce`. Moving
out a capture that was taken through a non-owning borrow reports `E0205` (or `E0901` for partial
moves through `&T`).

For a pair with an owned `left` field, `fn [move pair]() => pair.left` returns that owner.
The call consumes the closure (`FnOnce`) and drops the remaining fields. If `left.size` is
an `i32`, then `fn [move pair]() => pair.left.size` copies the size and can run repeatedly.

```agni run expect-exit=42
module closures::move_capture;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

fn finish(j: Job): i32 { return j.id; }

fn main(): i32 {
    let a = Job { id: 10 };
    var tick = fn [move a](): i32 { a.id = a.id + 1; return a.id; };
    tick();
    let b = Job { id: 30 };
    let once = fn [move b](): i32 => finish(move b);
    return tick() + once();
}
```

```agni expect-error=E0201
module closures::move_once;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

fn finish(j: Job): i32 { return j.id; }

fn main(): i32 {
    let b = Job { id: 20 };
    let once = fn [move b](): i32 => finish(move b);
    return once() + once();
}
```

A closure nested in a closure may list an enclosing closure's capture too (`fn [move x]` inside
`fn [move x]`): the enclosing closure then gives it away, so it becomes `FnOnce`. If the
enclosing closure captures a noncopyable binding by reference while the nested closure attempts
`[move x]`, moving it out from the enclosing borrow fails (`E0901`; list `[move x]` on the
enclosing closure as well, or let both infer the move when `x` is an owned local).

## Owned closures

`new fn [move x](..) { .. }` boxes a closure on the heap; where an `own Fn(A): R`,
`own FnMut(A): R` or `own FnOnce(A): R` is expected, the box becomes that owned closure, which a
struct field can hold, a function can return and a caller can drop at any time. Capture-free `fn`
items, `fn(A): R` function pointers, and capture-free closure literals (`fn(x) => x + 1`) also
coerce directly to `own Fn`, `own FnMut`, or `own FnOnce` with zero heap allocation (`null` env).
Captured boxes must own everything they use (the all-owned rule): a boxed closure that still
borrows a name is `E0207` (list it with `move`; note that inside `new fn`, an unmutated `Copy`
capture without borrows is inferred copied automatically, while mutating an un-listed `Copy`
capture fails with `E0207` to prevent silently mutating a copy—write `new fn [move x]` if an
independent copy should mutate). Calling `own Fn` borrows it; calling `own FnMut` needs a `var` binding (`E0104`
otherwise); calling `own FnOnce` consumes it (a second call is `E0201`) and frees the box. Each
capture is dropped once, when the owner is dropped or the `FnOnce` call ends. A closure that moves
a capture out (`FnOnce` by its body) boxes only as `own FnOnce` (`E0423` as `own Fn` / `own
FnMut`). A closure calling a captured `own FnMut` is itself `FnMut`; calling a captured `own FnOnce`
consumes it (inferred `[move f]` for an owned local, or list `[move f]` explicitly) and the closure becomes `FnOnce`.

Pass `&f` for an `own Fn` where a matching `&Fn` is expected. Pass `&mut f`
for an `own FnMut` where a matching `&mut FnMut` is expected. The owner keeps
its captures and must stay in place until the last use of the borrow.
Borrow the owner directly. The erased closure has no separate value to read
with `*f`. An `own FnOnce` still needs a consuming call.

An owned callback can hide a suspended operation in its captures. Every
`own Fn`, `own FnMut` and `own FnOnce` therefore keeps its cleanup, including a
callback with trivial captures. Move it, call it or let it drop. Passing it to
`memory::forget` gives E0102 and a safe `Uninit.write` gives E0830. Borrowed
callbacks and function pointers own no captures.

```agni run expect-exit=42
module closures::owned;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

struct Handler { on_event: own Fn(i32): i32; }

fn make(base: i32): own Fn(i32): i32 {
    let job = Job { id: base };
    return new fn [move job](k: i32): i32 => job.id + k;
}

fn main(): i32 {
    let h = Handler { on_event: make(30) };
    let n = Job { id: 0 };
    var count: own FnMut(): i32 = new fn [move n](): i32 { n.id += 1; return n.id; };
    count();
    let f = move h.on_event;
    let last: own FnOnce(): i32 = new fn [move f](): i32 => f(10);
    return last() + count();
}
```

```agni run expect-exit=42
module closures::owned_once;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

fn finish(job: Job): i32 {
    return job.id;
}

fn later(job: Job): own FnOnce(i32): i32 {
    return new fn [move job](k: i32): i32 => finish(move job) + k;
}

fn main(): i32 {
    let done = later(Job { id: 40 });
    return done(2);
}
```

```agni expect-error=E0207
module closures::owned_borrow;

fn main() {
    let limit = 3;
    let r = &limit;
    let check: own Fn(i32): bool = new fn(v: i32): bool => v < *r;
}
```

A plain `fn(A): R` pointer conforms to `Fn(A): R` (so to `FnMut` and `FnOnce` too): it meets
every closure bound, and `&p` is an `&Fn(A): R` like `&c` (the vtable's call loads the pointer
and calls through it). An `extern C fn` pointer conforms to nothing (`E0423`). Inside a generic fn a
bounded `f: &F` (or `&mut F` for `FnMut`) passes on as `&Fn` (or `&mut FnMut`); each instance
builds the vtable for its F. An `F: FnMut` parameter cannot become a shared `&Fn` (`E0423`).

```agni run expect-exit=42
module closures::erased_pointer;

fn double(v: i32): i32 {
    return v * 2;
}

fn run(f: &Fn(i32): i32, x: i32): i32 {
    return f(x);
}

fn erase<F: Fn(i32): i32>(f: &F, x: i32): i32 {
    return run(f, x);
}

fn main(): i32 {
    let p: fn(i32): i32 = double;
    let k = 10;
    let add = fn(v: i32): i32 => v + k;
    return run(&p, 5) + erase(&p, 6) + erase(&add, 10);
}
```

**Not yet (E0901)** A closure cannot use the fallible allocation form
`try new fn`. The ordinary `new fn` form stops the program on allocation failure.

```agni expect-error=E0901
module closures::fallible_box;

import std::memory::AllocError;

fn make(k: i32) fails AllocError {
    let f = try new fn [move k](): i32 => k;
    return ok();
}
```

## What does not work yet

Calling `FnOnce` consumes the closure. Pass an `own FnOnce` or take a
type parameter bounded by `FnOnce`. A borrowed `&FnOnce` cannot provide
the owner.

```agni expect-error=E0901
module closures::borrowed_once;

fn run(f: &FnOnce(): i32): i32 { return f(); }
fn main() {}
```

An ordinary struct or enum cannot put a closure bound on a type parameter
(`E0901`). A `ref struct` can store a borrowing closure with a `ref F`
parameter.

```agni run expect-exit=42
module closures::borrowed_holder;

ref struct Hold<ref F: Fn(): i32> { f: F; }

fn main(): i32 {
    let k = 42;
    let h = Hold { f: fn(): i32 => k };
    return (h.f)();
}
```

```agni expect-error=E0901
module closures::struct_bound;

struct Hold<F: Fn(): i32> { f: F; }
fn main() {}
```

```agni expect-error=E0901
module closures::enum_bound;

enum Job<F: Fn(): i32> { run { f: F }, }
fn main() {}
```

On a function parameter, the [thread markers](23-threads.md#what-may-cross)
`Share` and `Transfer` may accompany a closure bound. Combining it with
another interface bound gives `E0901`.

```agni run expect-exit=42
module closures::markers;

fn run<F: Fn(): i32 + Share + Transfer>(f: F): i32 { return f(); }
fn main(): i32 { return run(fn(): i32 => 42); }
```

```agni expect-error=E0901
module closures::extra_bound;

interface Label { fn label(): i32; }
fn run<F: Fn(): i32 + Label>(f: F): i32 { return f(); }
fn main() {}
```

**Not yet (E0901)** A closure cannot implicitly borrow a whole noncopyable
ref struct, including a borrowing `FnMut` closure. Capture it with `move`, or
read a disjoint field directly.

```agni expect-error=E0901
module closures::capture_view;

ref struct View { p: &mut i32; }

fn read_view(v: &View): i32 { return *v.p; }

fn read(v: View): i32 {
    let f = fn(): i32 => read_view(&v);
    return f();
}
```

**Not yet (E0901)** A closure cannot reassign a captured reference.
To change the value it points to, assign through `*r`.

```agni expect-error=E0901
module closures::reassign;

fn rebind(r: &mut i32, q: &mut i32) {
    var f = fn() { r = q; };
    f();
}
```

**Not yet (E0901)** A local binding in a closure cannot reuse the name
of a captured variable.

```agni expect-error=E0901
module closures::rebind;

fn main() {
    let k = 1;
    let f = fn(): i32 {
        let initial = k;
        let k = 2;
        return initial + k;
    };
}
```

**Not yet (E0901)** A function returning a borrow (including a `ref struct`
holding one) cannot become a function pointer because `fn(A): R` types have no
`from` clause to track borrow provenance. Passing such a named function or
non-capturing closure directly to a generic callback bound (such as
`Result.map_err`, which also requires an owned error type `E2` rather than
`ref E2`) hits `E0901`. Call the function directly or handle the `Result` with
`match`.

```agni expect-error=E0901
module closures::borrow_result;

fn first(x: &i32): &i32 { return x; }
fn main() { let f = first; }
```

```agni run expect-exit=7
module closures::borrow_result_match;

ref struct InnerErr {
    code: &i32;
}

ref struct WrappedErr {
    cause: &i32;
}

fn wrap(e: InnerErr): WrappedErr from e {
    return WrappedErr { cause: e.code };
}

fn fail_with(x: &i32): i32 fails InnerErr from x {
    return err(InnerErr { code: x });
}

fn map_borrowed(x: &i32): i32 fails WrappedErr from x {
    match (fail_with(x)) {
        ok(v) => { return ok(v); }
        err(e) => { return err(wrap(e)); }
    }
}

fn main(): i32 {
    let code = 7;
    match (map_borrowed(&code)) {
        ok(_) => { return 0; }
        err(w) => {
            let p: &i32 = w.cause;
            return *p;
        }
    }
}
```

An `export C fn` uses the C calling convention. Its address has the type
`extern C fn(T): R` described in [chapter 17](17-c-interop.md).

## Counter-Intuitive Behavior & Watch-Outs

- **`FnMut` bound parameters and `own FnMut` bindings require `var`, even in generics (`E0104`)**: Writing `fn repeat<F: FnMut()>(f: F)` without `var f: F` fails with `E0104` at `f()` because calling `FnMut` takes `&mut f`. The same `E0104` applies to `let g: own FnMut() = ...; g();` and to a `let` closure that captures and calls an `FnMut` closure (`let o = fn [move c]() => c(); o();`).
- **`new fn` infers copies for unmutated `Copy` captures, but rejects mutating them without `[move x]` (`E0207`)**: In `new fn() => x + 1`, a `Copy` local `x` is implicitly copied; however, `new fn() { count += 1; }` fails with `E0207` so you never mutate a hidden copy by accident. Write `new fn [move count]() { count += 1; }` if you want the box to own and mutate its own copy.
- **Unlisted owned move-out infers `[move x]` (`FnOnce`)**: Writing `let once = fn() => finish(move a);` without `[move a]` compiles and infers `[move a]`, moving `a` out of the outer scope (`E0201` if you still use `a` afterwards).
- **`--lint` warns on over-strict bounds (`W0934`) and redundant `ref` (`W0935`)**: `agni check FILE.agni --lint` suggests relaxing `<F: Fn()>` to `FnMut` / `FnOnce` when appropriate (`W0934`) and flags redundant `<ref F: Fn()>` without `+ Transfer` (`W0935`, because `Fn` bounds already imply `ref`).
- **Generic parameter order with `Fn` + markers**: `F: Fn(): i32 + Share + Transfer` is allowed, whereas combining `Fn` with an ordinary user interface (`F: Fn() + Label`) is `E0901`.

An `FnMut` generic parameter or a closure calling a captured `FnMut` must be bound with `var`, otherwise calling it fails with `E0104`:

```agni expect-error=E0104
module closures::fnmut_let_bound;

fn call_twice<F: FnMut()>(f: F) {
    f();
    f();
}

fn main() {
    var count = 0;
    call_twice(fn() { count += 1; });
}
```

Mutating a `Copy` variable inside `new fn` without `[move x]` fails with `E0207`:

```agni expect-error=E0207
module closures::box_mut_copy;

fn main() {
    var k = 0;
    var f: own FnMut(): i32 = new fn(): i32 { k += 1; return k; };
    discard f();
}
```

An unmutated `Copy` capture inside `new fn` is copied automatically, and moving an owned local out inside a closure infers `[move a]`:

```agni run expect-exit=42
module closures::inferred_captures;

struct Token { v: i32; }
drop fn Token(self: &mut Token) {}
fn consume(t: Token): i32 { return t.v; }

fn main(): i32 {
    let offset = 2;
    let add: own Fn(i32): i32 = new fn(x: i32): i32 => x + offset;
    let tok = Token { v: 30 };
    let once = fn(): i32 => consume(move tok);
    return add(10) + once();
}
```
