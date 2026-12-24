# Structs and methods

An Agni struct is a plain value type, like a C struct: named fields, no hidden header, no inheritance. Methods
are ordinary functions whose first parameter is the receiver, declared with `fn Type.name`.

## Mental model

If you are new to structs and interfaces, picture three separate building blocks:

- **A `struct` is a labeled bundle of fields.** Unlike classes in Python, Java, or C++, a struct carries
  zero hidden runtime metadata (no vtable pointer, no object header, no inheritance hierarchy). Copying a
  struct of integers copies just its bytes.
- **A method is just a function attached to a type.** Writing `fn Counter.advance(self: &mut Counter)`
  declares a module-level function that can be called with dot syntax (`counter.advance()`). The type of
  `self` decides whether the method reads (`&Counter`), mutates (`&mut Counter`), or consumes (`Counter`)
  the value.
- **An `interface` is a named capability contract.** Any struct or enum can promise `impl Shape` and supply
  the required methods. You can then write generic functions (`fn area<T: Shape>(x: &T)`) that specialize
  at compile time, or interface references (`&Shape`, `own Shape`) that carry a pointer to the value plus
  its method table at run time.

## Layout and ABI rules

| Record kind | Field ordering & padding | ABI / storage rules | Restrictions |
|---|---|---|---|
| `struct` (default) | Compiler-controlled layout; no hidden vptr or header | Zero-overhead value aggregate; query offsets via `std::memory::offset_of` | Not guaranteed C-compatible across targets |
| `c struct` | Exact C declaration order with target natural alignment and tail padding | Matches MSVC x64 / SysV x64 / AAPCS64 C rules; valid in `extern C` / `export C` | No native-only field types, generics, or `drop fn` (`E0609`); cannot be `ref struct` (`E0207`) |
| `c union` | All fields at offset `0`; size = max field size rounded to max align | Matches C union ABI | Member read/write/borrow requires `unsafe { }` (`E0612`) |
| `@layout::packed` | Alignment capped at 1 (no inter-field padding) | Compact wire/binary layout | Safe `&` / `&mut` / `self` borrow of misaligned field rejected (`E0833`); copy out or use `&raw`; no cleanup |
| `@layout::bits(W)` | Bit-packed integer field of width `W` | Integer types only (`0 < W <= width(T)`) | Any `&` / `&mut` / `&raw` rejected (`E0833`); bad width or out-of-range const write is `E0842` |
| `@layout::gpu(...)` | Validated against std140 / std430 / scalar shader layout rules | CPU offsets and strides must match GPU rules | Misaligned offset, stride mismatch, `bool`, pointer, or bitfield fails `E0841` |

## Declaring and initializing

```agni run expect-exit=41
module structs::basics;

struct Position {
    x: i32;
    y: i32;
}

struct Player {
    position: Position;
    health: u8;
}

fn new_player(): Player {
    return { position: { x: 20, y: 21 }, health: 100 };
}

fn main(): i32 {
    var player = new_player();
    let saved = player;
    player.position.x += 1;
    return saved.position.x + saved.position.y;
}
```

- Fields end with `;` and always carry a type.
- `{ field: value, ... }` is a *contextual initializer*: its type comes from what is expected (the declared
  type, the return type, the enclosing field). The compiler never guesses a struct from the field names.
- `Player { ... }` names the type explicitly, for places with no expected type: `let p = Player { ... };`.
- Supply each field without a default exactly once. Omitting a field with a
  default uses its declared value. Fields do not get an implicit zero.
- `let saved = player;` copies here, because every field of `Player` is a copyable scalar. Structs that own
  resources move instead (chapter 5).

A field default is a constant expression. Both local and static initializers
can omit that field. An explicit value overrides the default.

```agni run expect-exit=42
module structs::field_defaults;

struct Config { retries: u32 = 3; }
static DEFAULT: Config = Config {};

fn main(): u32 {
    let config = Config {};
    let custom = Config { retries: 36 };
    return config.retries + DEFAULT.retries + custom.retries;
}
```

In a local initializer, a missing required field gives `E0103` and a
duplicate field gives `E0101`. In a static initializer, a missing field gives `E0102` and a duplicate field gives `E0101`.

```agni expect-error=E0103
module structs::missing;

struct Size {
    width: i32;
    height: i32;
}

fn main(): i32 {
    let size: Size = { width: 3 };
    return size.width;
}
```

### Copy-update record literals

A named struct literal can copy omitted fields from an existing value with `..base`:

```agni run expect-exit=42
module structs::copy_update;

struct Settings {
    tickets: i32;
    workers: i32;
    retries: i32;
}

fn main(): i32 {
    let base = Settings { tickets: 1, workers: 4, retries: 3 };
    let next = Settings { tickets: 2, ..base };
    if (next.workers != 4 || next.retries != 3) {
        return 1;
    }
    return next.tickets * 20 + 2;
}
```

- Only owned, non-linear, `Copy` Agni structs support `..base`; bare `{ ..base }`, enum variants,
  foreign-layout/packed/bitfield structs, `ref struct` / borrow-carrying types, and non-`Copy` types
  are rejected (`E0102`).
- Omitted fields are copied from `base` with normal field-accessibility checks. Writing `..move base`
  is rejected (`E0102`) because the base is copied, not moved.
- **Evaluation order:** explicit field expressions evaluate left-to-right, and **`..base` is evaluated
  LAST**. When migrating from `var s = get_base(); s.x = next();`, be careful if `get_base()` and
  `next()` share side effects, because `Settings { x: next(), ..get_base() }` runs `next()` before
  `get_base()`.

- **Contextual `{ field: value }` resolution:** Bare `{ ... }` resolves *only* when an expected type flows top-down (typed `let`, function argument, `return`, enclosing field, or `match` arm). The compiler never guesses a struct from field names. Static declarations require explicit `Type { ... }` (`E0901` on bare `{ ... }`, `E0102` on missing field vs `E0103` locally).
- **Copy-update literals (`..base`):** Allowed only on owned, non-linear, `Copy` Agni structs; explicit fields evaluate left-to-right, and `..base` evaluates **last**.
- **Bare generic template literals:** Writing `Pair { first: a, second: b }` without type arguments infers type parameters from field values; every type parameter must be constrained (`E0102`).

## Receiver borrowing and dispatch

| Declaration | Effective `self` | Dispatch / call syntax | Borrowing semantics |
|---|---|---|---|
| `fn T.m(...)` | `self: &Self` | Static (`x.m()`, autoref `&x`) | Shared loan on `x` (field-scoped in-module; `.{&f}` on `pub fn`) |
| `mut fn T.m(...)` | `self: &mut Self` | Static (`x.m()`, autoref `&mut x`) | Exclusive loan on mutable place `x` (`E0104` on `let`); two-phase autoref |
| `move fn T.m(...)` | `self: Self` | Static (`(move x).m()` or `x.m()` if `Copy`) | Moves value into method (`E0205` if non-`Copy` without `move`) |
| `fn T::f(...)` | none (associated fn) | Static (`T::f(...)`, `T::f(...)` via bound, `.f(...)` contextually) | No receiver; invalid through `&I` (`E0421`) |
| `&I` / `&mut I` | fat pointer `(data, vtable)` (16B) | Dynamic indirect call via vtable | Borrows concrete value; per-method object safety (`E0421`) |
| `own I` | heap-boxed erased object | Dynamic indirect call via vtable | Move-only unique owner (`new Concrete { ... }`); drops concrete type |

## Structural `Copy` derivation and capabilities

- **Private / module-local types:** `Copy` is derived structurally—a `struct` or `enum` is `Copy` iff every field/payload is `Copy` and the type has no `drop fn` and is not `linear`.
- **Public types (`pub struct` / `pub enum`):** Exposing `Copy` or `Plain` across module boundaries should be promised explicitly (`W0931` preview warns when a `pub` type satisfies `Copy` or `Plain` structurally without declaring it).
- **Capability interactions:** `Plain` permits safe raw byte reinterpretation (`E0832` otherwise); `Owned` excludes borrowed types; `Share` / `Transfer` govern static and thread safety (`E0863`).

## Methods

```agni run expect-exit=11
module structs::methods;

struct Counter {
    value: i32;
    step: i32;
}

fn Counter::create(step: i32): Counter {
    return { value: 0, step: step };
}

mut fn Counter.advance() {
    self.value += self.step;
}

fn Counter.current(): i32 {
    return self.value;
}

fn main(): i32 {
    var counter = Counter::create(5);
    counter.advance();
    counter.advance();
    let other = Counter { value: 1, step: 2 };
    return counter.current() + other.value;
}
```

- `fn Counter.create(...)` has no `self`: it is a factory, called as `Counter.create(5)`. There are no
  constructors, overloads or implicit conversions; a factory is an ordinary function that returns the value.
- The receiver's type says how the method sees the value: `self: &Counter` reads it, `self: &mut Counter`
  may change it, `self: Counter` takes a copy (or the value itself, for move types).
- `counter.advance()` borrows `counter` automatically to match the receiver. Other arguments that are
  references need an explicit `&` or `&mut` (chapter 6).
- Method names are unique per type; there is no overloading.
- A method cannot share a name with a field on the same struct (`E0101`), so `s.name` is never ambiguous
  between reading a field and calling a method:

```agni expect-error=E0101
module structs::field_method_collision;

struct Boxed {
    value: i32;
}

fn Boxed.value(): i32 => self.value;

fn main() {}
```

A `&mut` receiver needs a mutable place, so calling `advance` on a `let` binding is an error:

```agni expect-error=E0104
module structs::receiver;

struct Counter {
    value: i32;
}

mut fn Counter.advance() {
    self.value += 1;
}

fn main(): i32 {
    let counter: Counter = { value: 1 };
    counter.advance();
    return counter.value;
}
```

## Expression bodies

A function or method whose body is one expression may write `=> expression;` instead of a block. It
means exactly `{ return expression; }`, or `{ expression; }` when the result is `void`:

```agni run expect-exit=7
module structs::expression_bodies;

enum ParseError {
    empty,
}

struct Player {
    health: i32;
}

fn Player.is_alive(): bool => self.health > 0;

mut fn Player.heal() => self.add(2);

mut fn Player.add(amount: i32) {
    self.health += amount;
}

fn checked(value: i32): i32 fails ParseError => ok(value);

fn doubled(value: i32): i32 fails ParseError => checked(value * 2);

fn main(): i32 {
    var player = Player { health: 1 };
    player.heal();
    if (!player.is_alive()) {
        return 0;
    }
    return match doubled(2) {
        ok(value) => value + player.health,
        err(_) => 0,
    };
}
```

- The return type is still written; `=>` never infers it.
- A `fails` function returns its result as with `return`: `=> ok(value)` or `=> other_fallible_call()`.
- Blocks never return a value implicitly: a body that needs statements, `defer` or several exits uses a
  block with `return`. `=> { ... }` is an error (E0003).

## Visibility

Structs, fields and methods are private to their module unless marked `pub`, and `pub struct` does not make
its fields public. Outside the module, a struct with a private field can only be built by a factory in its
own module:

```agni file=shapes/circle.agni
module shapes::circle;

pub struct Circle {
    pub radius: i32;
    id: i32;
}

pub fn Circle::create(radius: i32): Circle {
    return { radius: radius, id: 7 };
}

pub fn Circle.diameter(): i32 {
    return self.radius * 2;
}
```

```agni run expect-exit=10 file=main.agni
module structs::visibility;

import shapes::circle;

fn main(): i32 {
    let ring = circle::Circle::create(5);
    return ring.diameter();
}
```

Short methods can use `=> expression` for the result. See the
[default method example](#default-methods) below.

## Generics

Functions, structs, enums and `type` aliases take generic parameters after their name: type
parameters with optional `+`-joined interface bounds, and `const` parameters with an integer type.
Type arguments follow a type name (`Pair<u8, i32>`, `Mat<3, -4>`: a type, or an integer / char
literal for a `const` parameter). In an expression, `name<...>` reads as type arguments only when
the matching `>` is followed by `(`, `.`, `::` or `{` (`size_of<i32>()`); otherwise `<` is a
comparison.

Each argument set of a generic struct or enum is its own type (`Pair<u8, u16>`). A method
`fn Pair.make(..)` takes the struct's parameters; `Self` in its signature and body is
`Pair<A, B>`, and a call names the instance on the type (`Pair<u8, u16>.make(..)`) or through a
generic alias (`Twin<u8>.make(..)`). The definition never repeats them: `fn Pair<A, B>.make`,
`fn Holder<T>.I<A>.m` and `type Holder<T>.I<A>.Name` are `E0419` (write `fn Pair.make`).

```agni run expect-exit=7
module structs::generic_pair;

struct Pair<A, B> {
    first: A;
    second: B;
}

type Twin<T> = Pair<T, T>;

fn Pair::make(first: A, second: B): Self {
    return Self { first: move first, second: move second };
}

fn main(): i32 {
    let p = Pair<u8, u16>::make(1, 2);
    let t = Twin<i32>::make(3, 4);
    return (p.first as i32) + t.second - (p.second as i32) + 4;
}
```

The one exception is a *bounded member*: re-spelling every parameter, in order, to add bounds.
`fn Cell<T: ops::Eq>.same` exists only on instances whose `T` implements `ops::Eq`; a call on
another instance is `E0414`, with a hint naming the statement and method to add. Renaming,
dropping or adding a parameter is still `E0419`. Std uses the same form for view methods
(`fn Slice<T: ops::Eq>.contains`, so `view.contains(&x)` after `import std::slice`).

```agni run expect-exit=0
module structs::bounded_member;
import std::ops;

struct Cell<T> {
    v: T;
}

fn Cell<T: ops::Eq>.same(other: &Self): bool {
    return self.v.eq(&other.v);
}

fn main(): i32 {
    let a = Cell<u32> { v: 7 };
    let b = Cell<u32> { v: 8 };
    if (!a.same(&a) || a.same(&b)) {
        return 1;
    }
    return 0;
}
```

An instance nests at most 256 levels of generic type arguments: a generic fn or destructor that
instantiates itself with ever larger arguments (`f<T>` calling `f<Holder<T>>`) stops with `E0002`.

A literal or variant payload that names the template bare (`Pair { .. }`, `Opt.some { .. }`)
with no expected instance infers the arguments from its field values, like a generic call
infers from its arguments (`2` alone is `i32`); a parameter no field determines is `E0102`.

A bounded parameter's associated types work in the template as in a generic fn: with
`struct Core<B: Backend> { raw: B.Device; }`, a method writes `fn Core.get(self: &Core<B>): &B.Device`,
and `Core<Null>` stores `Null`'s `Device` in `raw`.

A `const N: usize` parameter (any integer type) on a struct or enum takes an integer literal,
optionally negative, range-checked against its type, or an enclosing const parameter
(`Buf<T, N>` inside a template's own fields). It sizes array fields (`T[N]`), and each value is
its own instance with its own layout: `Buf<u8, 4>` and `Buf<u8, 5>` are different types. A type
where a constant belongs (or the reverse) is `E0102`.

```agni run expect-exit=26
module structs::generic_const;

import std::memory;

struct Buf<T, const N: usize> {
    items: T[N];
    used: usize;
}

struct Pair<A, B> {
    first: A;
    second: B;
}

fn main(): i32 {
    let b = Buf<u8, 4> { items: [1, 2, 3, 4], used: 2 };
    let p = Pair { first: 3 as u8, second: 5 };
    let size = memory::size_of<Buf<u8, 9>>() as i32;
    return (b.items[3] as i32) + (p.first as i32) + p.second + size - 10;
}
```

Functions can also take constant parameters. Here the call infers `N` from
an array. The buffer implements an interface and has a destructor. Its
method can use the constant declared on the type.

```agni run expect-exit=4
module structs::constant_members;

interface Size { fn len(): usize; }
struct Buf<const N: usize>: Size { data: u8[N]; }

fn Buf.len(): usize { return N; }
drop fn Buf(self: &mut Self) {}

fn size<const N: usize>(a: &u8[N]): usize { return N; }

fn main(): i32 {
    let b = Buf<2> { data: [1, 2] };
    return (b.len() + size(&b.data)) as i32;
}
```

**Not yet (E0102)** A struct literal without an expected type cannot infer a constant
argument from its fields. Write `Buf<2>` as above.

```agni expect-error=E0102
module structs::constant_inference;

struct Buf<const N: usize> { data: u8[N]; }

fn main() {
    let b = Buf { data: [1 as u8, 2 as u8] };
}
```

**Not yet (E0901)** Generic aliases cannot declare constant parameters.

```agni expect-error=E0901
module structs::constant_alias;

type Bytes<const N: usize> = u8[N];

fn main() {}
```

Fields of a generic struct may declare concrete defaults (defaults that do not depend on a type or const parameter).

```agni
module structs::generic_field_default;

struct Config<T> {
    retries: u32 = 3;
    data: T;
}

fn main(): u32 {
    let config = Config<u8> { data: 5 };
    return config.retries;
}
```

### Phantom type parameters

A type parameter no field uses is a phantom: a compile-time tag that costs nothing at run time
(R4-3, D-C318). `Pipeline<Bind, Push, Vert>` holds one `u32`, so it is 4 bytes for every
argument set, yet `Pipeline<NoGroups, Push, Vertex>` and `Pipeline<NoGroups, u8, u8>` are
different types: passing one where the other is expected is `E0102`. Nothing is inferred from
fields (there are none to infer from), so a literal names its arguments, or a call takes them
from its signature, an argument, or the expected type. Bounds and receiver-less calls on a
phantom work as on any parameter (`Bind.slots()`). A phantom follows the usual admission rules:
a borrowed argument needs `<ref T>` (E0213), `<linear T>` with a linear argument makes the instance
linear (it must be consumed like the argument, `E0208`), and a plain `T` given a linear argument
is `E0126`.

```agni run expect-exit=0
module structs::phantom;

import std::memory;

interface Layout {
    fn Self::slots(): u32;
}

struct NoGroups: Layout { }

fn NoGroups::slots(): u32 {
    return 0;
}

struct Vertex {
    x: f32;
    y: f32;
}

struct Pipeline<Bind: Layout, Push, Vert> {
    key: u32;
}

fn Pipeline.groups(): u32 {
    return Bind::slots() + self.key;
}

fn make<G: Layout, P, V>(key: u32): Pipeline<G, P, V> {
    return Pipeline<G, P, V> { key: key };
}

fn draw(p: &Pipeline<NoGroups, u32, Vertex>): u32 {
    return p.groups();
}

fn main(): u32 {
    let tri: Pipeline<NoGroups, u32, Vertex> = make(3);
    if (memory::size_of<Pipeline<NoGroups, u32, Vertex>>() != 4) {
        return 1;
    }
    return draw(&tri) - 3;
}
```

## Interfaces

An `interface` lists requirements: method signatures and associated `type` names. A type
promises an interface in its declaration head, `struct Sprite impl Drawable, Debug { .. }` (also
`enum Shape impl Drawable { .. }` and `c enum Color: u32 impl Hash { .. }`, where `:` is only the
representation), and meets each requirement with ordinary module-scope members: `fn T.m` for a
method and `type T.Name = X;` for an associated type. A method can also
use a default supplied by the interface. One `fn T.m` can meet several
same-named requirements with compatible signatures. `Self` is the conforming type inside every `fn T.m`, and `Self.Name` reads
its associated type.

A type from another module, or a primitive, conforms through a statement `T impl I;` in a module
that defines one of the parts: the interface, or a type named in its arguments. `u32 impl Hash;`
lives in `Hash`'s module, next to its `fn u32.hash`. In T's own module put
unconditional conformances on the declaration. A [conditional conformance](#conditional-conformance)
uses a separate statement. A module owning none of the
parts may not declare the conformance (`E0415`), and one (interface, arguments, type) conforms at
most once across the program (`E0418`). A generic bound `T: Hash` is met only by a declared
conformance, never by a matching method alone (`E0414`).

```agni run expect-exit=12
module structs::interfaces;

interface Area {
    type Unit;
    fn area(): Self::Unit;
}

interface Hash {
    fn hash(): u64;
}

struct Rect: Area, Hash {
    w: i32;
    h: i32;
}

type Rect::Unit = i32;

fn Rect.area(): i32 {
    return self.w * self.h;
}

fn Rect.hash(): u64 {
    return (self.w as u64) * 31 + (self.h as u64);
}

u32 impl Hash;

fn u32.hash(): u64 {
    return ((*self) as u64) * 31;
}

fn spread<T: Hash>(item: &T): u64 {
    return item.hash() % 10;
}

fn main(): i32 {
    let r = Rect { w: 2, h: 3 };
    let k: u32 = 1;
    return r.area() + (spread(&r) as i32) + (spread(&k) as i32);
}
```

When two conformances of one type declare the same member, say `Mul<i32>` and `Mul<Vec3>`
both requiring `mul` and `Output`, the short `fn Vec3.mul` / `type Vec3.Output` would be
ambiguous (`E0416`). Qualify the member with the conformance: `type Vec3.Mul<i32>.Output = Vec3;`
and `fn Vec3.Mul<i32>.mul(..)`. A call to a qualified method names it the same way.

```agni run expect-exit=20
module structs::qualified;

interface Mul<R> {
    type Output;
    move fn mul(rhs: R): Self::Output;
}

struct Vec3: Mul<i32>, Mul<Vec3> {
    x: i32;
    y: i32;
    z: i32;
}

type Vec3::Mul<i32>::Output = Vec3;
type Vec3::Mul<Vec3>::Output = i32;

move fn Vec3::Mul<i32>.mul(rhs: i32): Vec3 {
    return Vec3 { x: self.x * rhs, y: self.y * rhs, z: self.z * rhs };
}

move fn Vec3::Mul<Vec3>.mul(rhs: Vec3): i32 {
    return self.x * rhs.x + self.y * rhs.y + self.z * rhs.z;
}

fn main(): i32 {
    let v = Vec3 { x: 1, y: 2, z: 3 };
    let scaled = Vec3::Mul<i32>::mul(v, 2);
    let dot = Vec3::Mul<Vec3>::mul(v, v);
    return scaled.z + dot;
}
```

A generic struct's list covers every instance: `struct Holder<T: Score> impl Score` makes each
`Holder<X>` conform, and its methods use `T` through the bound. Each instance is bound-checked
when it is formed.

```agni run expect-exit=10
module structs::holder;

interface Score {
    fn score(): i32;
}

struct Points: Score {
    n: i32;
}

fn Points.score(): i32 {
    return self.n;
}

struct Holder<T: Score>: Score {
    item: T;
}

fn Holder.score(): i32 {
    return self.item.score() + 1;
}

fn best<T: Score>(item: &T): i32 {
    return item.score();
}

fn main(): i32 {
    let h = Holder<Points> { item: Points { n: 5 } };
    let twice = Holder<Holder<Points>> { item: Holder<Points> { item: Points { n: 2 } } };
    return best(&h) + best(&twice);
}
```

When the interface and the type are both `pub`, the methods that meet it must be `pub` too
(`E0417`); `pub` on a `T impl I;` statement is a syntax error, since exposure follows the
interface and the type. `unsafe` before an interface in a list (`struct Foo impl unsafe Alloc`)
or a statement (`u8 impl unsafe Alloc;`) is required exactly when the interface is an
`unsafe interface` ([chapter 14](14-unsafe-raw-memory.md#unsafe-blocks-and-functions); missing:
`E0422`, on a safe interface: `E0102`). The [thread rules](23-threads.md#what-may-cross)
use the `Share` and `Transfer` markers. The old `impl I for T { .. }` block is removed: it is `E0003` with a note naming
the form above. The interface errors `E0412`-`E0418` and `E0423` have examples in
[Diagnostics](13-diagnostics.md#interface-and-conformance-errors).

### Associated constants

An interface can require a constant. Each implementing type supplies its
own value. The concrete type's constant can set an array length.

```agni run expect-exit=4
module structs::concrete_length;

interface Length { const N: usize; }
struct Line: Length { a: u32; }
const Line::N: usize = 4;

fn main(): i32 {
    let row: u32[Line::N] = [0; Line::N];
    return row.len() as i32;
}
```

**Not yet (E0901)** An interface cannot supply a default value for an
associated constant.

```agni expect-error=E0901
module structs::constant_default;

interface Length { const N: usize = 4; }
```

**Not yet (E0901)** A generic body cannot use a type parameter's
associated constant as an array length.

```agni expect-error=E0901
module structs::parameter_length;

interface Length { const N: usize; }

fn length<T: Length>(): usize {
    let row: u32[T.N] = [0; T.N];
    return row.len();
}
```

### Default methods

An interface can provide a body for a method. The default can call other
requirements. Here `Points` implements `base` with an expression body and
uses the default `total`. Defining `fn Points.total` would override it.

```agni run expect-exit=42
module structs::defaults;

interface Score {
    fn base(): i32;
    fn total(): i32 {
        return self.base() + 2;
    }
}

struct Points: Score { n: i32; }

fn Points.base(): i32 => self.n;

fn main(): i32 {
    let p = Points { n: 40 };
    let score: &Score = &p;
    return score.total();
}
```

If two interfaces provide competing defaults, implement the method explicitly.
Leaving the choice to the compiler fails with `E0416`.

```agni expect-error=E0416
module structs::ambiguous_default;

interface A { fn size(): i32 { return 1; } }
interface B { fn size(): i32 { return 2; } }
struct Both: A, B {}

fn main() {}
```

### Conditional conformance

A type can implement an interface only for the instances that satisfy a
bound. In this example `Box<T>` can hold any ordinary `T`. Comparing two
boxes requires `T` to implement equality.

```agni run expect-exit=42
module structs::conditional;

import std::ops;

struct Box<T> { item: T; }
Box<T: ops::Eq> impl ops::Eq;

fn Box<T: ops::Eq>.eq(other: &Self): bool {
    return self.item.eq(&other.item);
}

fn main(): i32 {
    let a = Box<u32> { item: 7 };
    let b = Box<u32> { item: 7 };
    if (a == b) {
        return 42;
    }
    return 1;
}
```

### Interface functions without `self`

A requirement may leave out `self`: `fn make(v: i32): Self;` is a factory every implementor
provides as `fn T.make`. Concrete code calls it on the type (`Counter.make(1)`). Generic code
holds no value to call it on, so it names the type parameter instead: `T.make(1)` calls the
requirement of `T`'s bound, and each instance calls its own type's fn directly (static
dispatch, no table). When two bounds declare the same name, qualify the call with the
interface, `T.Maker.make(1)` (`E0416` otherwise). A `self` requirement can be called the same
way (`T.get(&t)` is `t.get()`). Calling a receiver-less requirement on a value is `E0102`, and
through `&I` it is `E0421`: there is no value to find the table.

```agni run expect-exit=21
module structs::factories;

interface Maker {
    fn Self::make(v: i32): Self;
    fn get(): i32;
}

struct Counter: Maker {
    n: i32;
}

fn Counter::make(v: i32): Counter {
    return Counter { n: v };
}

fn Counter.get(): i32 {
    return self.n;
}

struct Doubler: Maker {
    n: i32;
}

fn Doubler::make(v: i32): Doubler {
    return Doubler { n: v * 2 };
}

fn Doubler.get(): i32 {
    return self.n;
}

fn build<T: Maker>(v: i32): i32 {
    let made = T::make(v);
    return made.get();
}

fn main(): i32 {
    return build<Counter>(5) + build<Doubler>(5) + Counter::make(6).get();
}
```

### Interface references

`&I` and `&mut I` borrow any value whose type implements `I` and call its methods through a
table chosen at run time (dynamic dispatch). `&T` converts to `&I` where an `&I` is expected,
and `&mut T` to `&mut I`. One function then serves every implementor:

```agni run expect-exit=42
module structs::shapes;

interface Shape {
    fn area(): i32;
    mut fn grow(by: i32);
}

struct Square: Shape {
    side: i32;
}

fn Square.area(): i32 {
    return self.side * self.side;
}

mut fn Square.grow(by: i32) {
    self.side = self.side + by;
}

struct Rect: Shape {
    w: i32;
    h: i32;
}

fn Rect.area(): i32 {
    return self.w * self.h;
}

mut fn Rect.grow(by: i32) {
    self.w = self.w + by;
}

fn measure(shape: &Shape): i32 {
    return shape.area();
}

fn main(): i32 {
    var s = Square { side: 3 };
    let r = Rect { w: 2, h: 4 };
    let grown: &mut Shape = &mut s;
    grown.grow(1);
    return measure(&s) + measure(&r) + 18;
}
```

An interface reference is two pointers: the value and the table of `T`'s methods for `I`
(`memory::size_of<&I>()` is 16). It borrows the value exactly like `&T`, so the value cannot
change while the reference is live (`E0202`). It has no readable referent: `*r` is `E0102`; call
its methods instead.

Each method is checked on its own (spec §11 Object safety). A requirement that takes no `self`,
takes `self` by value, is generic, or mentions `Self` in a parameter or the result cannot be
called through `&I` (`E0421` at the call); `&I` stays usable for the other methods. A
`self: &mut Self` method needs `&mut I`.

Inside a generic function, `&T` converts to `&I` when `T` is bounded by `I` (`fn f<T: Shape>(t: &T)
{ let s: &Shape = t; }`): each instance gets the table of its own `T`. A generic type instance
converts too (`&Holder<u8>` to `&Shape`, `&Failing<Heap>` to `&Allocator`); each instance has its own table.

Arrays of `&I` work like any array of borrowed elements (`let xs: (&Shape)[2] = [&a, &b];`):
the array holds every element's loans. When you iterate over a `Slice<&Shape>`, each
`x` has type `&&Shape`. Write `x.area()` to call the shared method. It means
`(*x).area()` and reads the inner interface reference once. A function that takes
an ordinary `&Shape` argument still needs `*x`.

A generic interface such as `Read<T>` can have implementations. Borrow a
concrete implementor to call its method.

```agni run expect-exit=42
module structs::concrete_reader;

interface Read<T> { fn read(): T; }
struct Answer: Read<i32> {}
fn Answer.read(): i32 => 42;

fn read(r: &Answer): i32 { return r.read(); }

fn main(): i32 {
    let a = Answer {};
    return read(&a);
}
```

An interface reference cannot target a generic interface (`&I<A>`, `E0901`),
even when all the type arguments are known.

```agni expect-error=E0901
module structs::generic_reader;

interface Read<T> { fn read(): T; }
fn read(r: &Read<i32>): i32 { return r.read(); }
fn main() {}
```

Use `&Shape` to borrow an implementation, a generic bound to take it
by value statically, or `own Shape` (`new Concrete { ... }`) to heap-box an erased
interface object that you can pass, move, and store without a generic parameter
(alongside [owned callable types](18-closures.md)):

```agni run expect-exit=42
module structs::owned_interface;

interface Shape { fn area(): i32; }
struct Circle: Shape { val: i32; }
fn Circle.area(): i32 => self.val;

fn take(shape: own Shape): i32 { return shape.area(); }

fn main(): i32 {
    let s: own Shape = new Circle { val: 42 };
    return take(move s);
}
```

## Language mode 2026

When using `language = "2026"` (the default mode), Agni uses a streamlined OO syntax while keeping
the same value-type layout, ownership, and interface rules. See the OO syntax migration guide
(`docs/migration/oo-syntax.md`) to migrate legacy code with `agni fix --migrate=oo-syntax`.

```agni ignore
module structs::mode_2026;

interface Damageable {
    mut fn take_damage(amount: i32);
}

interface Healable {
    mut fn heal(amount: i32);
}

interface Living: Damageable, Healable {}

struct Health: Living {
    value: i32;
}

mut fn Health.take_damage(amount: i32) {
    self.value -= amount;
}

mut fn Health.heal(amount: i32) {
    self.value += amount;
}

struct Player: Living(health) {
    health: Health;
}

struct Point {
    x: i32;
    y: i32;
}

fn Point::create(x: i32, y: i32 = 0): Point {
    return Point { x, y };
}

fn Point.sum(): i32 => self.x + self.y;

move fn Point.into_x(): i32 => self.x;

fn main(): i32 {
    let origin: Point = .create(100);
    let p = Point::create(20, 22);
    return origin.x + p.sum() + p.into_x() - 120;
}
```

Key rules in `language = "2026"`:

- **Implicit receivers.** On a method declared on a type, `fn` binds `self: &Self`, `mut fn` binds
  `self: &mut Self`, and `move fn` binds `self: Self`. Omit `self` from the parameter list.
- **Preserved explicit receiver forms.** Write explicit receivers for `pin self`, field-scoped views
  (`self: &mut World.{entities, clock}`), and destructors (`drop fn T(self: &mut T) { ... }`).
- **`fn Type::name` and `::` type-level access.** Declare and call associated/static functions with
  `::` (`fn Point::create(...)`, `Point::create(20, 22)`, `T::make(1)`), and qualify interface paths
  with `::` (`fn Vec3::Mul<i32>.mul(...)`, `Vec3::Mul<i32>::mul(v, 2)`). Instance method declarations
  and member access continue to use `.` (`fn Point.sum()`, `p.sum()`).
- **Direct conformances.** Declare unconditional conformances on the type head with `:` instead of
  `impl`: `struct S: I { ... }` (and `struct S: unsafe I { ... }` for an `unsafe interface`).
  Conditional conformances (`Box<T: Eq> impl Eq;`) and standalone conformances (`u32 impl Hash;`) keep
  their `impl` statements.
- **Interface composition.** Combine super-interfaces directly with `:`:
  `interface Living: Damageable, Healable`.
- **Explicit field delegation.** Forward an interface's requirements to a field in the type head:
  `struct Player: Living(health)`.
- **Struct field shorthand.** When a local variable matches the field name, write `Point { x, y }`
  instead of `Point { x: x, y: y }`.
- **Contextual calls.** When the expected type is known from context (a typed `let`, argument, or
  return), call a factory with a leading dot: `let p: Point = .create(100);`.
- **Trailing constant parameter defaults.** Functions and inherent methods may supply trailing constant
  default arguments (`fn Point::create(x: i32, y: i32 = 0): Point`). Defaults apply to direct calls
  only, are forbidden on interface requirements and on concrete implementations of interface
  requirements, and there are no named arguments.

## Unsafe code

`unsafe fn`, `unsafe { }` blocks, raw pointers, layout queries and byte-level operations have
their own chapter: [Unsafe and raw memory](14-unsafe-raw-memory.md).

## Why this design

- **Flat `fn T.m` methods instead of `impl` blocks or classes.** Keeping every method at module top level
  avoids deeply indented blocks, makes every method directly searchable by `Type.name`, and eliminates C++
  access-specifier blocks and implicit `this` confusion (`self: &T` vs `self: &mut T` is explicit in every
  signature).
- **No constructors, no overloading, no inheritance.** Factories are ordinary functions (`Counter.create`),
  each method name does one job, and shared behavior uses interfaces + composition rather than fragile base
  classes.
- **Contextual `{ field: value }` initializers without field-name guessing.** Guessing a struct type from
  its field names breaks silently when two structs share field names (`x`, `y`). Contextual initializers
  work only where the compiler already knows the target type, while `Point { x: 1, y: 2 }` works anywhere.
- **Coherence via orphan (`E0415`) and uniqueness (`E0418`) rules.** Requiring `T impl I;` to live in
  the module defining `I`, `T`, or one of `I`'s type arguments prevents two dependencies from giving the
  same type conflicting implementations of an interface.
- **Per-method object safety (`E0421`).** Instead of banning `&I` whenever *any* method on `I` mentions
  `Self` or takes generics, Agni allows `&I` for the object-safe methods and rejects only calls to the
  non-object-safe methods (`E0421`).

## Coming from C, C++, and Rust

| Concept | C / C++ | Rust | Agni |
|---|---|---|---|
| Data layout | `struct` / `class` (vptr if virtual) | `struct` (no hidden header) | `struct` (no hidden header, no inheritance) |
| Methods | `T::m()` inside class body (implicit `this`) | `impl T { fn m(&self) }` | `fn T.m(self: &Self)` at module scope |
| Field vs method name | Cannot collide in same class | Can collide (`(s.f)()`) | Cannot collide (`E0101`) |
| Constructors | `T(...)` overloaded ctors | Associated fn `T::new()` | Factory fn `T.create()` (no overloading) |
| Interfaces / polymorphism | Abstract base class / templates / concepts | `trait` + `impl T for U` / `dyn Trait` | `interface` + `T impl I;` / `&I` / `own I` |
| Static dispatch | Templates (`template<typename T>`) | `fn f<T: Trait>(x: &T)` | `fn f<T: Interface>(x: &T)` |
| Dynamic dispatch | `Base*` (1 vptr per object) | `&dyn Trait` / `Box<dyn Trait>` | `&I` (2 pointers, 16B) / `own I` |
| Generic member specialization | Template specialization | `impl<T: Eq> Box<T>` | `fn Box<T: ops::Eq>.same` / `Box<T: Eq> impl Eq;` |

## Watch-outs

- **Static initializers differ from local initializers.** A `static` cannot use a bare contextual
  `{ ... }` initializer (`E0901`; write `Type { ... }`). Missing fields in a
  `static Type { ... }` initializer report `E0102` rather than `E0103` (duplicate fields report `E0101`):

```agni expect-error=E0102
module structs::static_missing_field;

struct Pair {
    a: i32;
    b: i32;
}

static G: Pair = Pair { a: 1 };

fn main() {}
```

- **Repeating owner type parameters is `E0419`, except for bounded members.** Write `fn Pair.make(...)`,
  not `fn Pair<A, B>.make(...)`. When adding bounds on an existing generic owner (`fn Cell<T: ops::Eq>.same`),
  you must re-spell **every** owner parameter in order; dropping or renaming one is `E0419`.
- **Generic recursion caps at 256 nesting levels (`E0002`).** Unbounded polymorphic recursion (`f<Holder<T>>`)
  stops cleanly with `E0002` instead of hanging codegen.
- **Public interface + public type = public methods (`E0417`).** If both the type and the interface are
  `pub`, every conforming method must be `pub` too (`E0417`), and writing `pub` before `T impl I;` is a
  syntax error (`E0003`).
- **Interface reference `&I` failures happen at the call (`E0421`).** Forming `let r: &I = &x;` succeeds
  even if `I` has a generic method or a receiverless factory; calling that specific non-object-safe method
  through `r` produces `E0421`.
- **`unsafe interface` requires `impl unsafe` (`E0422`, `E0102`, `W0930`).** Omitting `unsafe` on an
  `unsafe interface` conformance is `E0422`, putting `unsafe` on a safe interface is `E0102`, and
  redundant `impl unsafe` marker assertions emit `W0930` under `--lint`.
- **`Deref` shadowing and oversized field-scoped views (`W0936`, `W0929`).** Under `--lint`, an outer
  method/field that shadows a `Deref` target member warns `W0936`, and a `pub fn` field-scoped receiver
  view `.{...}` wider than the body uses warns `W0929`.
