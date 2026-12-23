# Operators on your own types

Built-in numeric types keep their section 5 operators. A struct or enum gets an operator only by
implementing the matching interface from `std::ops` (spec section 11 Operators): `a + b` on a `Vec2`
calls `fn Vec2.add`. Nothing else is overloadable: `&&`, `||`, `??`, assignment, `move`, `&`, `as`
and the wrapping operators (`+%` ..) stay built in.

## Mental Model

When the compiler sees an operator like `a + b`, `a == b`, `a < b`, or `a[i]` on a user type, it rewrites the syntax into a call on an interface from `std::ops`:

1. **Left-operand dispatch**: For binary operators (`a + b`, `a == b`), the **left** operand's type chooses which `std::ops` conformance applies (`a.add(b)` or `a.eq(&b)`). Mixed-type operations (`Vec2 * f32` vs `f32 * Vec2`) are separate conformances on the left type (`Vec2 impl ops::Mul<f32>` vs `f32 impl ops::Mul<Vec2>`).
2. **Value vs borrow receivers**: Arithmetic and bitwise operators (`Add`..`BitNot`) take `self` by value (`self: Self, rhs: Rhs`), matching small copyable math types or consumed owners, while comparison and indexing (`Eq`, `Order`, `Index`, `IndexMut`) borrow `&Self` (or `&mut Self`) so comparing or reading never moves or copies large structs.
3. **Associated `Output` type**: Arithmetic/unary interfaces name their result type through `type T.Output = ...;` (or qualified `type T.ops::Mul<f32>.Output = ...;` when a type has multiple `Mul` conformances).
4. **Derived `Eq`, `Order`, and `Clone`**: `std::ops::Eq`, `std::ops::Order`, and `std::ops::Clone` include `const for` default bodies over `meta::fields` and `meta::variants`. Writing `struct Point impl ops::Eq, ops::Order, ops::Clone` generates field-by-field equality, lexicographical ordering, and cloning automatically with zero boilerplate.

## Why This Design

- **`std::ops` interfaces vs C++ free functions**: In C++, `operator+` can be declared as a free function anywhere and discovered via argument-dependent lookup (ADL), often creating subtle overload ambiguities or hidden implicit conversions. Anchoring operators to `std::ops` interfaces enforces coherence (`E0415` prevents orphan implementations outside the owning module) and keeps dispatch predictable.
- **No `PartialEq` / `PartialOrd` split (`Order` requires `Eq`, floats omit `Order`)**: Rust splits equality and ordering into four traits (`PartialEq`/`Eq`/`PartialOrd`/`Ord`) mainly because `f32`/`f64` have `NaN`. Agni keeps a single `Eq` and a single total `Order`, and excludes `f32`/`f64` from `Order` (`E0414` in generic `<T: Order>` bounds). Generic sorting, heaps, and `OrderedMap` always get a true total order.
- **Generic `T: ops::Add` fixes `Output = T`**: Requiring every generic numeric function to spell `Output = T` makes simple chains like `a + b + c` verbose. Fixing `Output = T` inside `<T: ops::Add>` lets generic arithmetic chain naturally while catching incompatible `Output` types (`E0420`) at instantiation.
- **Non-overloadable control & memory operators**: Keeping `&&`, `||`, `??`, `=`, `move`, `&`, and `as` built-in guarantees short-circuiting, explicit ownership transfer, and borrow-checker clarity.

## Coming from C / C++ / Rust

| Feature | C / C++ | Rust | Agni |
|---|---|---|---|
| Mechanism | C: none; C++: `operator+` member or ADL free fn | `std::ops::Add` trait + `impl Add<Rhs> for T` | `std::ops::Add` interface + `T impl ops::Add<Rhs>` |
| Compound assignment (`+=`) | Separate `operator+=` | Separate `AddAssign` trait | Rewrites `p += v` to `p = p + v` (or `*a.index_mut(i) += v`) |
| Equality & ordering | `operator==`, `<=>` (C++20); `==`/`<` on floats | `PartialEq`/`Eq`, `PartialOrd`/`Ord` | `ops::Eq`, `ops::Order` (requires `Eq`; floats omit `Order`) |
| Auto-derivation | `= default` (C++20) | `#[derive(PartialEq, Eq, PartialOrd, Ord, Clone)]` | `impl ops::Eq, ops::Order, ops::Clone` (`const for` default bodies) |
| Indexing (`a[i]`) | `operator[]` (by value/ref) | `Index` / `IndexMut` (`*a.index(i)`) | `ops::Index` / `ops::IndexMut` (`*a.index(i)` / `*a.index_mut(i)`) |
| Scalar on left (`2.0 * v`) | Free `operator*(double, Vec2)` | `impl Mul<Vec2> for f64` (in `Vec2`'s crate) | `f32 impl ops::Mul<Vec2>;` (in `Vec2`'s module) |

| Operators | Interface | Method |
|---|---|---|
| `+ - * / %` | `Add<Rhs = Self>`, `Sub`, `Mul`, `Div`, `Rem` | `add(self: Self, rhs: Rhs): Self.Output` .. |
| unary `-` | `Neg` | `neg(self: Self): Self.Output` |
| `& \| ^` | `BitAnd`, `BitOr`, `BitXor` | `bitand` / `bitor` / `bitxor` |
| `<< >>` | `Shl<Rhs = Self>`, `Shr` | `shl` / `shr` |
| unary `~` | `BitNot` | `bitnot` |
| `== !=` | `Eq<Rhs = Self>` | `eq(self: &Self, other: &Rhs): bool` |
| `< <= > >=` | `Order` (requires `Eq`) | `compare(self: &Self, other: &Self): Ordering` |

## Arithmetic and equality

The left operand's type picks the conformance; `Output` names the result type.

```agni run expect-exit=42
module manual::ops_add;
import std::ops;

struct Vec2: ops::Add, ops::Eq { x: i32; y: i32; }
type Vec2::ops::Add::Output = Vec2;

move fn Vec2.add(rhs: Vec2): Vec2 { return Vec2 { x: self.x + rhs.x, y: self.y + rhs.y }; }
fn Vec2.eq(other: &Vec2): bool { return self.x == other.x && self.y == other.y; }

fn main(): i32 {
    var p = Vec2 { x: 20, y: 1 };
    p += Vec2 { x: 1, y: 1 };      // compound assignment: `p = p + ..`, needs a copyable type
    if (p != Vec2 { x: 21, y: 2 }) { return 1; }  // `!=` is `!p.eq(&..)`
    return p.x * p.y;
}
```

Mixed operand types are separate conformances (`impl ops::Mul<i32>, ops::Mul<Vec2>`), each with a
qualified method `fn Vec2.ops::Mul<i32>.mul(..)`; the right operand's type picks between them.

## Derived equality (`Eq`), ordering (`Order`), and cloning (`Clone`)

Structs and enums whose fields or variant payloads all implement `ops::Eq` get member-wise `==` and `!=` automatically from `impl ops::Eq` without writing `fn T.eq`. Likewise, structs and enums whose fields or variant payloads all implement `ops::Order` get lexicographical `<`, `<=`, `>`, `>=`, and `compare` automatically from `impl ops::Eq, ops::Order`. Structs whose visible fields all implement `ops::Clone` inherit member-wise `fn clone(self: &Self): Self` from `impl ops::Clone` (primitives, `String`, `Option<T: Clone>`, `Result<T: Clone, E: Clone>`, `ArrayList<T: Clone>`, `Map`, `OrderedMap`, and `Set` implement `ops::Clone`). Enums or structs with non-`pub` fields (unless annotated `@meta::fields("all")`) provide their own `fn T.clone`.

```agni run expect-exit=42
module manual::ops_derive_eq_clone;
import std::ops::Clone;
import std::ops::Eq;
import std::string::String;

pub struct Tag: Eq, Clone {
    pub id: i32;
    pub label: String;
}

fn main(): i32 {
    let a = Tag { id: 42, label: String::from("v1") };
    var b = a.clone();
    if (a != b) { return 1; }
    b.label.push_str("-copy");
    if (a == b) { return 2; }
    return b.id;
}
```

## Ordering

`a < b` is `a.compare(&b).is_lt()` (likewise `is_le`, `is_gt`, `is_ge`). `compare` returns
`ops::Ordering` (`less`, `equal`, `greater`). A type implementing `Order` must implement `Eq` too.
Floating-point types never implement `Order` (NaN has no place in a total order).

```agni run expect-exit=42
module manual::ops_order;
import std::ops::Eq;
import std::ops::Order;
import std::ops::Ordering;

struct Version: Eq, Order { major: i32; minor: i32; }

fn Version.eq(other: &Version): bool {
    return self.major == other.major && self.minor == other.minor;
}
fn Version.compare(other: &Version): Ordering {
    if (self.major != other.major) {
        if (self.major < other.major) { return Ordering::less; }
        return Ordering::greater;
    }
    if (self.minor < other.minor) { return Ordering::less; }
    if (self.minor > other.minor) { return Ordering::greater; }
    return Ordering::equal;
}

fn main(): i32 {
    let old = Version { major: 1, minor: 9 };
    let next = Version { major: 2, minor: 0 };
    if (!(old < next) || next <= old || old >= next) { return 1; }
    return 42;
}
```

## Shared slice equality

`std::ops` provides a conditional conformance `Slice<T: Eq> impl Eq` that compares length first and
then elements in index order. With `std::ops` imported, `a == b`, `a != b`, and `ops::Eq` bounds work
on shared slices whenever `T: ops::Eq`; `std::slice` preserves legacy `a.eq(b)` compatibility:

```agni run expect-exit=42
module manual::ops_slice_eq;
import std::ops;
import std::slice;

fn main(): i32 {
    let a: i32[3] = [1, 2, 3];
    let b: i32[3] = [1, 2, 3];
    let c: i32[2] = [1, 2];
    let sa: Slice<i32> = a[..];
    let sb: Slice<i32> = b[..];
    let sc: Slice<i32> = c[..];
    if (!(sa == sb) || sa == sc || !sa.eq(sb)) { return 1; }
    return 42;
}
```

## Counter-Intuitive Behavior & Watch-Outs

- **A local interface named `Add` or `Mul` does not overload `+` or `*` (`E0102`)**: Only the compiler-recognized `std::ops` interfaces activate operator syntax (even when imported under an alias such as `import std::ops::Mul as Times;`). Using `+` on a type without `std::ops::Add` fails with `E0102`.
- **`+=` on a variable requires a `Copy` (or re-assignable) value, not a separate interface**: `p += q` lowers to `p = p + q` (consuming `p` and assigning back), so `T` must implement `Add` whose `Output` matches `T`. On an indexed slot `a[i] += q`, the compiler uses `ops::IndexMut` so `a` is borrowed once exclusively.
- **Operator methods cannot declare `fails` (`E0413`)**: `+`, `*`, `==`, `<`, and `[]` have no fallible error channel; handle invalid inputs via `Result`-returning methods or trap like built-in arithmetic.
- **`impl ops::Clone` rejects structs with private fields (`E0835` `static_assert`)**: Unlike derived `Eq` and `Order`, `Clone`'s default `const for` body enforces `!meta::has_hidden<Self>()` via `static_assert` so it never silently skips a private field. Make all fields `pub`, add `@meta::fields("all")`, or write `fn T.clone` yourself.
- **Generic `Order` already implies `Eq`**: Writing `<T: ops::Order + ops::Eq<i32>>` fails because `Order` brings `Eq<T>` into scope, creating two conflicting `Eq` specializations.
- **Writing through `a[i]` without `IndexMut` is `E0104`, not `E0102`**: A read-only container implementing `ops::Index` reports `E0104` (immutable place) on `a[i] = v`.

Derived `Eq` and `Order` compare struct fields in declaration order without writing `eq` or `compare` by hand:

```agni run expect-exit=0
module manual::ops_derive_order;
import std::ops::{Eq, Order};

struct SemVer: Eq, Order {
    major: i32;
    minor: i32;
    patch: i32;
}

fn main(): i32 {
    let a = SemVer { major: 1, minor: 2, patch: 0 };
    let b = SemVer { major: 1, minor: 3, patch: 0 };
    if (!(a < b) || a >= b || a == b) { return 1; }
    return 0;
}
```

Operator methods cannot declare `fails` (`E0413`), and assigning through `a[i]` without `ops::IndexMut` reports `E0104`:

```agni expect-error=E0413
module manual::ops_no_fails;
import std::ops;

struct SafeInt: ops::Add { v: i32; }
type SafeInt::Output = SafeInt;
move fn SafeInt.add(rhs: SafeInt): SafeInt fails i32 {
    return ok(SafeInt { v: self.v + rhs.v });
}
```

```agni expect-error=E0104
module manual::ops_readonly_index;
import std::ops;

struct ReadOnly: ops::Index { items: i32[2]; }
type ReadOnly::Output = i32;
fn ReadOnly.index(i: usize): &i32 { return &self.items[i]; }

fn main() {
    var r = ReadOnly { items: [1, 2] };
    r[0] = 9;
}
```

The second example imports the interfaces as symbols (`import std::ops::Order;`) so it can omit the
`ops::` prefix. Imports and re-exports preserve the operator even under a different name. After
`import std::ops::Mul as Times;`, a statement such as `f32 impl Times<Vec2>;` can provide
`f32 * Vec2`. A locally declared interface named `Mul` gives you ordinary methods only.

## Generic code

Inside a generic function an operator on a type parameter needs the matching bound:
`a + b` on `T: ops::Add` calls the bound's `add`. An operator bound means `Output = T` inside the
body, so `a + b` is a `T` (and `T.Output` is another name for `T`). Built-in
types meet the `ops` bounds through their own operators: integers implement `Eq`, `Order`, the
arithmetic and the bit interfaces (`Neg` only when signed), floats `Eq`, `Add`, `Sub`, `Mul`,
`Div` and `Neg` (no `Order`, no `Rem`), `bool` only `Eq`. An instance for a built-in type compiles to
the plain operator, so generic code costs nothing over hand-written code.

`T: ops::Order` also lets you use `==`, `!=`, `.eq` and helpers that require `ops::Eq`.
Writing both bounds still works. The two operands must have the same type for this guarantee.
A type that implements only `Eq<i32>` cannot use that implementation to satisfy its own
equality requirement. A generic parameter cannot combine `Order` and `Eq<i32>` because
that would name two specializations of `Eq`.

```agni run expect-exit=42
module manual::ops_generic;
import std::ops;

fn total<T: ops::Add + Copy>(a: T, b: T): T::Output { return a + b; }
fn smaller<T: ops::Order>(a: &T, b: &T): bool { return a < b; }

fn main(): i32 {
    let x: f32 = 0.5;
    let half = total(x, x);
    let low = 40;
    let high = 2;
    if (half != 1.0 || !smaller(&high, &low)) { return 1; }
    return total(low, high);
}
```

A bound without interface arguments takes the defaults, so `T: ops::Mul` means `Mul<T>`. Write the
arguments to ask for another conformance: `T: ops::Mul<f32>` is met by a type that declares exactly
`Mul<f32>` (a `Vec3` with only `Mul<i32>` is `E0414`). A built-in type meets it when every argument
is the type itself (`f32` meets `Mul<f32>`), or through a statement conformance
(`f32 impl ops::Mul<V>;` meets `T: ops::Mul<V>`).

Explicit bound arguments may also name enclosing type parameters, such as `T: ops::Mul<T>` or `L: Loader<T>`, substituted at each call or instantiation site.

```agni
module manual::mul_parameter;

import std::ops;

fn scale<T: ops::Mul<T>>(x: T) {}
```

### Chains on `T`

Every `std::ops` bound with an `Output` (`Add`, `Sub`, `Mul`, `Div`, `Rem`, `Neg`, the bit
interfaces and the shifts, with or without arguments; not `Index`) means `Output = T` in the
generic body. So operator results chain: `a + b + c`, `-a * b` and, with `T: ops::Mul<f32>`,
`v * 2.0 * 3.0` are all `T`. A type whose conformance has another `Output` (`Mul<f32>.Output = W`)
still conforms and works outside generic code, but using it for such a `T` is `E0420` at the call
(or the generic type) that picks it.

**Not yet (E0003)** A bound cannot specify an associated type with `Output = X`.

```agni expect-error=E0003
module manual::mul_output;

import std::ops;

fn scale<T: ops::Mul<i32, Output = i32>>(x: T) {}
```

With the default output type, the same bound covers each step of the chain.

```agni run expect-exit=42
module manual::ops_chains;
import std::ops;

struct Vec2: ops::Add, ops::Mul<f32>, ops::Eq { x: f32; y: f32; }
type Vec2::ops::Add::Output = Vec2;
type Vec2::ops::Mul<f32>::Output = Vec2;
move fn Vec2.add(o: Vec2): Vec2 { return Vec2 { x: self.x + o.x, y: self.y + o.y }; }
move fn Vec2::ops::Mul<f32>.mul(k: f32): Vec2 { return Vec2 { x: self.x * k, y: self.y * k }; }
fn Vec2.eq(other: &Vec2): bool { return self.x == other.x && self.y == other.y; }

fn sum3<T: ops::Add + Copy>(a: T, b: T, c: T): T { return a + b + c; }
fn grow<T: ops::Mul<f32> + Copy>(v: T): T { return v * 2.0 * 3.0; }

fn main(): i32 {
    let v = Vec2 { x: 1.0, y: 2.0 };
    let s: Vec2 = sum3(v, v, v);
    let g: Vec2 = grow(v);
    if (s != Vec2 { x: 3.0, y: 6.0 } || g != Vec2 { x: 6.0, y: 12.0 }) { return 1; }
    return sum3(40, 1, 1);
}
```

```agni expect-error=E0420
module manual::ops_output_other;
import std::ops;

struct Meters { v: f32; }
struct Feet: ops::Mul<f32> { v: f32; }
type Feet::ops::Mul<f32>::Output = Meters;
move fn Feet::ops::Mul<f32>.mul(k: f32): Meters { return Meters { v: self.v * k * 0.3048 }; }

fn twice<T: ops::Mul<f32> + Copy>(a: T): T { return a * 2.0; }

fn main() {
    let m = twice(Feet { v: 1.0 });
}
```

```agni run expect-exit=42
module manual::ops_bound_args;
import std::ops;

struct Vec2: ops::Mul<f32>, ops::Eq { x: f32; y: f32; }
type Vec2::ops::Mul<f32>::Output = Vec2;
move fn Vec2::ops::Mul<f32>.mul(k: f32): Vec2 { return Vec2 { x: self.x * k, y: self.y * k }; }
fn Vec2.eq(other: &Vec2): bool { return self.x == other.x && self.y == other.y; }

fn scaled<T: ops::Mul<f32> + Copy>(a: T, k: f32): T::Output { return a * k; }

fn main(): i32 {
    let v = scaled(Vec2 { x: 1.0, y: 2.0 }, 3.0);
    let f: f32 = 2.0;
    if (v != Vec2 { x: 3.0, y: 6.0 } || scaled(f, 4.0) != 8.0) { return 1; }
    return 42;
}
```

An operator's result type is its method's result (`Output`), not the left operand's type: with
`type V.ops::Mul<f32>.Output = W;`, `v * 2.0 == w` compares two `W`s (outside generic code). Operator methods cannot
declare `fails` (`E0413`); they may trap like built-in arithmetic.

## A built-in type on the left

`2.0 * v` has a built-in left operand, so the conformance lives on the scalar as a statement:
`f32 impl ops::Mul<Vec2>;` with its method `fn f32.ops::Mul<Vec2>.mul`. An untyped literal on the
left takes the statement's scalar type.

```agni run expect-exit=42
module manual::ops_scalar;
import std::ops;

struct Vec2: ops::Mul<f32> { x: f32; y: f32; }
type Vec2::ops::Mul<f32>::Output = Vec2;
move fn Vec2::ops::Mul<f32>.mul(k: f32): Vec2 { return Vec2 { x: self.x * k, y: self.y * k }; }

f32 impl ops::Mul<Vec2>;
type f32::ops::Mul<Vec2>::Output = Vec2;
pub move fn f32::ops::Mul<Vec2>.mul(v: Vec2): Vec2 { return v * self; }

fn main(): i32 {
    let v = 2.0 * Vec2 { x: 10.0, y: 11.0 };
    return (v.x + v.y) as i32;
}
```

## Indexing: `a[i]`

`ops::Index` gives `a[i]` to reads and `ops::IndexMut` to writes. `a[i]` is the place
`*a.index(i)`: copy it out, borrow it (`&a[i]`) or read a field (`a[i].x`). Assignment,
compound assignment (`a[i] += v`), `&mut a[i]` and a `&mut self` method call use
`*a.index_mut(i)` instead. `Idx` defaults to `usize`; one `type T.Output = X;` serves both
interfaces. Built-in arrays and views keep their own indexing.

```agni run expect-exit=42
module manual::ops_index;
import std::ops;

struct Scores: ops::Index, ops::IndexMut { items: i32[3]; }
type Scores::Output = i32;
fn Scores.index(i: usize): &i32 { return &self.items[i]; }
mut fn Scores.index_mut(i: usize): &mut i32 { return &mut self.items[i]; }

fn first<T: ops::Index>(t: &T): &T::Output { return &t[0]; }

fn main(): i32 {
    var s = Scores { items: [10, 20, 30] };
    s[0] = 2;
    s[1] += 10;
    let top: i32 = *first(&s);
    return top + s[1] + s[2] - 20;
}
```

The result borrows `a`: shared for a read, exclusive for a write. A live `&a[0]` blocks
`a[1] = v` (E0202), and a type without `IndexMut` cannot be written through `a[i]` (E0104).
A write evaluates the right side and the index before it borrows `a`, so `a[0] = a[1]`,
`a[0] += a[1]` and `a[a[0]] = v` work. A negative literal index (`ring[-1]`) takes the signed `Idx`.

```agni expect-error=E0202
module manual::ops_index_alias;
import std::ops;

struct Scores: ops::Index, ops::IndexMut { items: i32[3]; }
type Scores::Output = i32;
fn Scores.index(i: usize): &i32 { return &self.items[i]; }
mut fn Scores.index_mut(i: usize): &mut i32 { return &mut self.items[i]; }

fn main() {
    var s = Scores { items: [1, 2, 3] };
    let r = &s[0];
    s[1] = 5;
    let z = *r;
}
```

## Counter-Intuitive Behavior & Watch-Outs

- **A local interface named `Add` or `Mul` does not overload `+` or `*` (`E0102`)**: Only the compiler-recognized `std::ops` interfaces activate operator syntax (even when imported under an alias such as `import std::ops::Mul as Times;`). Using `+` on a type without `std::ops::Add` fails with `E0102`.
- **`+=` on a variable requires a `Copy` (or re-assignable) value, not a separate interface**: `p += q` lowers to `p = p + q` (consuming `p` and assigning back), so `T` must implement `Add` whose `Output` matches `T`. On an indexed slot `a[i] += q`, the compiler uses `ops::IndexMut` so `a` is borrowed once exclusively.
- **Operator methods cannot declare `fails` (`E0413`)**: `+`, `*`, `==`, `<`, and `[]` have no fallible error channel; handle invalid inputs via `Result`-returning methods or trap like built-in arithmetic.
- **`impl ops::Clone` rejects structs with private fields (`E0835` `static_assert`)**: Unlike derived `Eq` and `Order`, `Clone`'s default `const for` body enforces `!meta::has_hidden<Self>()` via `static_assert` so it never silently skips a private field. Make all fields `pub`, add `@meta::fields("all")`, or write `fn T.clone` yourself.
- **Generic `Order` already implies `Eq`**: Writing `<T: ops::Order + ops::Eq<i32>>` fails because `Order` brings `Eq<T>` into scope, creating two conflicting `Eq` specializations.
- **Writing through `a[i]` without `IndexMut` is `E0104`, not `E0102`**: A read-only container implementing `ops::Index` reports `E0104` (immutable place) on `a[i] = v`.

Derived `Eq` and `Order` compare struct fields in declaration order without writing `eq` or `compare` by hand:

```agni run expect-exit=0
module manual::ops_derive_order;
import std::ops::{Eq, Order};

struct SemVer: Eq, Order {
    major: i32;
    minor: i32;
    patch: i32;
}

fn main(): i32 {
    let a = SemVer { major: 1, minor: 2, patch: 0 };
    let b = SemVer { major: 1, minor: 3, patch: 0 };
    if (!(a < b) || a >= b || a == b) { return 1; }
    return 0;
}
```

Operator methods cannot declare `fails` (`E0413`), and assigning through `a[i]` without `ops::IndexMut` reports `E0104`:

```agni expect-error=E0413
module manual::ops_no_fails;
import std::ops;

struct SafeInt: ops::Add { v: i32; }
type SafeInt::Output = SafeInt;
move fn SafeInt.add(rhs: SafeInt): SafeInt fails i32 {
    return ok(SafeInt { v: self.v + rhs.v });
}
```

```agni expect-error=E0104
module manual::ops_readonly_index;
import std::ops;

struct ReadOnly: ops::Index { items: i32[2]; }
type ReadOnly::Output = i32;
fn ReadOnly.index(i: usize): &i32 { return &self.items[i]; }

fn main() {
    var r = ReadOnly { items: [1, 2] };
    r[0] = 9;
}
```
