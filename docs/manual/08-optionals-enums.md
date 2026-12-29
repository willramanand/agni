# Optionals, enums and `match`

Agni has no null pointers in ordinary types. "Maybe a value" is spelled `T?`; "one of several shapes" is an
`enum` whose variants may carry fields, taken apart with an exhaustive `match`.

## Mental model

- **Absence is part of the type (`T?`).** In languages with nullable references everywhere, any variable can
  unexpectedly be `null` and crash at runtime. In Agni, `Score` always holds a real `Score`, while
  `Score?` explicitly represents "either a `Score` or `null`". You cannot access fields on `Score?` until
  you unwrap it with `if let` or `??`.
- **An `enum` is a closed set of tagged shapes.** Unlike a C `enum` (which is just a named integer), an
  Agni `enum` can attach different payload fields to each variant — like a type-safe tagged union where
  the compiler guarantees you only read `.resize`'s `width` and `height` when the tag is actually `.resize`.
- **`match` is a compiler-verified switch.** Every `match` checks that all variants (or all integer/`char`
  values) are handled (`E0310`) and rejects unreachable or overlapping arms (`E0311`).

## Representation and layout

| Type | Layout / representation | Notes |
|---|---|---|
| `T*?` (nullable raw pointer) | Single pointer (null niche = `0`) | Zero tag overhead; matches C pointer ABI |
| `T?` (general optional) | Discriminant tag + aligned `T` payload | `null` sets tag absent; `T` promotes implicitly where `T?` is expected |
| `enum` (native, unbacked) | Compiler-chosen discriminant tag + max-payload union aligned to max payload alignment | No guaranteed C layout or tag ordering |
| `enum Name: <int>` (backed) | Explicit integer backing representation (`u8`..`u64`, `i8`..`i64`) | Fieldless variants map to explicit integer values (`.raw()`) |
| `c enum Name: <int>` | C ABI integer; open domain | Any integer bit pattern is valid; `match` requires `_` (`E0604`), no `as` (`E0605`) |
| `ref enum` | Same tagged union layout as `enum`, carrying merged loans of its payload variants | Subject to `ref struct` storage restrictions (`E0207`) |

## Pattern binding semantics and temporary lifetimes

| Form | Scrutinee ownership | Payload binding | Scrutinee temporary lifetime |
|---|---|---|---|
| `match x { ... }` | Copies `x` (or borrows if `&x`) | Value copy (or `&field` through `&x`) | Lives **through** the matched arm body |
| `match move x { ... }` | Moves `x` into match | Moves each bound field out (`drop fn` types -> `E0206`) | Lives through the matched arm body |
| `if (cond) { ... }` | Evaluates `cond: bool` | N/A | Dropped **before** entering either arm |
| `if let name = opt { ... }` | Unwraps optional `opt` (or borrows `&opt`) | Payload value or reference | Dropped **before** entering either arm |
| `if let .variant = x { ... }` | Same as `match x` | Variant field bindings | Lives **through** the arm body |

> **Lock-guard pitfall:** Because `if (cond)` and `if let name = ..` drop temporaries before entering the arm,
> bind any guard (such as `Mutex::lock()`) to a local variable first when it must remain held inside the arm.

## Diagnostic codes

| Code | Meaning |
|---|---|
| `E0102` | Using `T?` as `T`, comparing `T? == T`, or mismatching `|`-pattern binding types |
| `E0310` | Non-exhaustive `match` (missing variant, integer/`char` value, or `_` for `StringView`) |
| `E0311` | Duplicate, overlapping, or unreachable `match` arm (including guarded arm after unguarded) |
| `E0312` | Empty range pattern (`5..=3`, `3..3`) |
| `E0313` | `match` guard attempts to move any value |
| `E0604` / `E0605` | `c enum` `match` missing `_` / invalid `as` cast on `c enum` (use `from_raw` / `.raw()`) |

## Optionals: `T?`

```agni run expect-exit=42
module optionals::basics;

struct Score {
    points: i32;
}

fn find_score(found: bool): Score? {
    if (found) {
        return { points: 42 };
    }
    return null;
}

fn main(): i32 {
    let missing: i32? = null;
    let default_points = missing ?? 0;
    let score = if let s = find_score(true) { s } else { return 1; };
    return score.points + default_points;
}
```

- `T?` holds a `T` or `null`. A plain `T` converts to `T?` where one is expected (`return { points: 42 };`).
- `a ?? b` is `a`'s payload, or `b` when `a` is `null`. `??` short-circuits (skipping `b` when `a` is
  present) and is right-associative (`a ?? b ?? c` means `a ?? (b ?? c)`).
- `x == null` and `x != null` work on any optional `T?` without unwrapping.
- `a == b` and `a != b` compare two `T?` values when `T: ops::Eq` (`import std::ops;`): `null` equals
  `null`, and present values compare via `T.eq`. Comparing `opt == raw` directly stays rejected (`E0102`);
  use `opt.contains(&raw)` (`import std::option;`) for an exact payload match.
- `let x = opt ?? return;` / `return expr;` / `break;` / `continue;` (or `var x = ...`) unwraps `opt`
  into a local binding or exits immediately when `opt` is `null`.
- Inside a function, method, or closure whose outer return type is an optional `U?`, prefix `try opt`
  unwraps a genuine optional `T?` to `T` or exits as an ordinary `return null;` (running defers, cleanup,
  and normal linear-value checks `E0208`). Mixing families (`T?` inside `U fails E` or `U? fails E`, or
  `T fails E` inside `U?`) is rejected (`E0302`); use `ok_or(...)` or `?? return ok(null)` explicitly.
- `if let name = expr { ... }` runs the block with the payload bound to `name` when `expr` is not `null`; as an expression (`let x = if let v = opt { v } else { return ...; };`), each branch yields a value or diverges.
  `if let v = &o` / `&mut o` binds a reference to the payload in place instead of a copy.
  `if (cond)` and `if let name = ..` drop condition/scrutinee temporaries before entering either arm (bind a guard such as `Mutex::lock()` to a local first when it must cover the arm), whereas `match` and `if let .variant = ..` keep scrutinee temporaries alive through the arm.
- A `T?` is never used as a `T` by accident: that is a type error (`E0102`).

```agni expect-error=E0102
module optionals::unwrap;

fn main(): i32 {
    let maybe: i32? = 5;
    return maybe;
}
```

An optional constant can hold `null`. Use `??` to supply a fallback value.

```agni run expect-exit=42
module optionals::constant;

const NONE: i32? = null;

fn main(): i32 { return NONE ?? 42; }
```

**Not yet (E0003)** A `match` arm cannot use `null` as a pattern. Use `if let` to test for a value.

```agni expect-error=E0003
module optionals::null_arm;

fn main(): i32 {
    let v: i32? = 42;
    return match v { null => 0, _ => 42, };
}
```

With `std::ops` imported, two `T?` values compare with `==` / `!=` when `T: ops::Eq`. With
`std::option` imported, `opt.contains(&raw)` tests for a present payload equal to `raw`.

```agni run expect-exit=42
module optionals::compare;

import std::ops;
import std::option;

fn main(): i32 {
    let a: i32? = 1;
    let b: i32? = 1;
    let none: i32? = null;
    let target: i32 = 1;
    if (!(a == b) || a == none || none != null || !a.contains(&target) || none.contains(&target)) {
        return 1;
    }
    return 42;
}
```

Comparing an optional directly against a raw `T` remains a type error (`E0102`):

```agni expect-error=E0102
module optionals::compare_raw;

import std::ops;

fn main() {
    let a: i32? = 1;
    let same = a == 1;
}
```

A simple local `let` or `var` binding can combine `??` with `return [expr]`, `break`, or `continue`
to bail out on `null` while keeping normal scope cleanup and borrow rules:

```agni run expect-exit=42
module optionals::guard_binding;

fn double_or_zero(opt: i32?): i32 {
    let value = opt ?? return 0;
    return value * 2;
}

fn main(): i32 {
    var sum = double_or_zero(null) + double_or_zero(21);
    let items: (i32?)[2] = [null, 5];
    for (item in items) {
        let v = *item ?? continue;
        if (v == 5) {
            let stop = items[0] ?? break;
            sum += stop;
        }
    }
    return sum;
}
```

## Enums

```agni run expect-exit=42
module enums::basics;

enum Event {
    quit,
    resize { width: i32, height: i32 },
}

fn main(): i32 {
    let event = Event::resize { width: 20, height: 22 };
    return match event {
        .quit => 0,
        .resize { width, height } => width + height,
    };
}
```

- Variants are separated by `,`. A variant is a bare name or carries named fields in `{ ... }`.
- `Event.resize { ... }` names the variant fully; `.resize { ... }` works where an `Event` is expected
  (a typed `let`, an argument, a return).
- An enum with an owning payload (`own T`) is a move type (chapter 5).

## `match`

`match value { pattern => expression, ... }` is an expression. Each arm names a variant; `{ field }` binds a
payload field by value, `{ field: name }` binds it under another name, and leaving a field out ignores it.
Bindings are immutable. `_` matches anything left.

```agni run expect-exit=3
module enums::matching;

enum Shape {
    point,
    line { length: i32 },
    rect { width: i32, height: i32 },
}

fn area(shape: Shape): i32 {
    return match shape {
        .rect { width: w, height: h } => w * h,
        .line { length } => 0,
        _ => 0,
    };
}

fn main(): i32 {
    let small: Shape = .rect { width: 1, height: 3 };
    return area(small) + area(.point);
}
```

Every variant must be covered. A missing arm is `E0310`; an arm that can never run (a duplicate, or one after
`_`) is `E0311`:

```agni expect-error=E0310
module enums::exhaustive;

enum Light {
    red,
    yellow,
    green,
}

fn main(): i32 {
    let light: Light = .red;
    return match light {
        .red => 1,
        .green => 2,
    };
}
```

Variant patterns nest anywhere a pattern goes: `(true, .ping)`, `(.flag { on: true, n }, k)`,
`.wrap { inner: .ping }`, `ok(.pong)`; `E0310` names the missing combination (`(false, .pong)`). `let` / `for`
reject them (use `if let`).

A non-copyable enum must be matched with `match move value`: the whole value is consumed and each arm owns
the fields it binds.

A block arm of a value-producing `match` yields no value, so it must leave with `return` or a panic.
For example, `err(e) => { discard retire(move tex); return err(e); },`
returns from the enclosing function. Use a `match` statement for loop exits.

**Not yet (E0901)** A block arm in a `match` expression cannot exit a loop with `break`.

```agni expect-error=E0901
module enums::match_break;

fn main() {
    while (true) {
        let x = 1;
        let n = match x { 1 => { break; }, _ => 0, };
    }
}
```

**Not yet (E0901)** A block arm in a `match` expression cannot start another iteration with `continue`.

```agni expect-error=E0901
module enums::match_continue;

fn main() {
    var i = 0;
    while (i < 1) {
        i += 1;
        let n = match i { 1 => { continue; }, _ => 0, };
    }
}
```

An enum can have methods and a [destructor](07-cleanup.md). Here `tag`
matches through a shared reference, leaving `kind` with the caller.

```agni run expect-exit=42
module enums::borrowed_match;

enum Kind { one, two, }

fn Kind.tag(): i32 {
    return match self { .one => 42, .two => 0, };
}

drop fn Kind(self: &mut Kind) {}

fn main(): i32 {
    let kind: Kind = .one;
    return kind.tag();
}
```

## Matching values

`match` also takes an integer or a `char`. A pattern is a literal (`3`, `-1`, `'x'`), an inclusive range
`low..=high`, a half-open range `low..high` (stops before `high`), or several of those joined by `|`:

```agni run expect-exit=16
module enums::values;

fn class(c: char): i32 {
    return match c {
        'a'..='z' | 'A'..='Z' => 1,
        '0'..='9' | '_' => 2,
        ' ' | '\t' | '\n' => 3,
        _ => 0,
    };
}

fn sign(x: i8): i32 {
    return match x {
        -128..=-1 => -1,
        0 => 0,
        1..=127 => 1,
    };
}

fn size(n: u8): i32 {
    return match n {
        0..10 => 1,
        10..100 => 2,
        100..=255 => 3,
    };
}

fn main(): i32 {
    return class('q') + class('7') * 2 + class(' ') * 3 + sign(-5) + sign(100) + size(99) - 2 + 2;
}
```

`a..=b` includes `b`, `a..b` does not (`0..10` is `0..=9`, so `a..a` matches nothing: `E0312`). Without `_`, the patterns must cover every value of
the type, as `sign` does for `i8`; for `char` that is `'\u{0}'..='\u{D7FF}'` and `'\u{E000}'..='\u{10FFFF}'`.
A gap is `E0310`, naming the first value left out:

```agni expect-error=E0310
module enums::value_gap;

fn digit(d: u8): i32 {
    return match d {
        0..=8 => 1,
        10..=255 => 2,
    };
}

fn main(): i32 {
    return digit(3);
}
```

Arms are tested in no particular order, so two patterns that share a value (also two alternatives of one
`|`) are `E0311`, and a range whose low end is above its high end (`5..=3`) is `E0312`:

```agni expect-error=E0311
module enums::value_overlap;

fn bucket(x: i32): i32 {
    return match x {
        0..=10 => 1,
        5..=20 => 2,
        _ => 0,
    };
}

fn main(): i32 {
    return bucket(7);
}
```

```agni expect-error=E0312
module enums::value_empty;

fn pick(x: i32): i32 {
    return match x {
        5..=3 => 1,
        _ => 0,
    };
}

fn main(): i32 {
    return pick(4);
}
```

### Matching `StringView` literals

An exact `StringView` scrutinee can be matched against ordinary (`"..."`) or raw (`"""..."""`)
non-interpolated string literals, including ordered `|`-separated alternatives sharing a single arm body
(`"VEC4" | "MAT2" => 4,`). The scrutinee is evaluated once and arms/alternatives are tested byte-exact in
written order. Guards (`E0102`) and non-text or range alternatives (`E0003`) are rejected, a final `_`
wildcard is required (`E0310`), and duplicate (including identical decoded bytes in ordinary vs raw
spellings) or unreachable arms are rejected (`E0311`):

```agni run expect-exit=42
module enums::text_match;

import std::string::StringView;

fn code(kind: StringView): i32 {
    return match kind {
        "A" | "ALPHA" => 10,
        "B" => 32,
        """raw\n""" => 99,
        _ => 0,
    };
}

fn main(): i32 {
    return code("ALPHA") + code("B") + code("other");
}
```

## `if let` with a pattern

`if let PATTERN = value { ... } else { ... }` takes any `match` pattern: the block runs (with the
pattern's bindings) when `value` matches, the `else` otherwise. It is `match value { PATTERN => { ... }
_ => { ... } }`, so every `match` rule holds; `else if let` chains:

```agni run expect-exit=13
module enums::if_let;

enum Event { quit, damage { amount: i32 } }

fn score(e: Event): i32 {
    if let .damage { amount } = e {
        return amount;
    } else if let .quit = e {
        return 1;
    }
    return 0;
}

fn main(): i32 {
    var total = score(Event::damage { amount: 12 }) + score(Event::quit);
    if let 0..10 = total {
        total = 0;
    }
    return total;
}
```

The bindings live only inside the block (`E0100` after it). `if let name = optional` keeps its optional
meaning.

## Guards

`PATTERN if condition => ...` takes the arm only when `condition` is true; it runs after the pattern
binds, so it can test the bindings. A false guard moves on to the next arms in order:

```agni run expect-exit=42
module enums::guards;

enum Event { quit, damage { amount: i32 } }

fn score(e: Event): i32 {
    return match e {
        .damage { amount } if amount > 10 => 30,
        .damage { amount } => amount,
        _ => 0,
    };
}

fn main(): i32 {
    return score(Event::damage { amount: 12 }) + score(Event::damage { amount: 6 }) + score(Event::quit) + 6;
}
```

A guarded arm never counts toward exhaustiveness (`E0310`: still write the unguarded arm or `_`), and an
arm with a guard after an unguarded arm for the same variant is unreachable (`E0311`). The guard must
be `bool` and may read or borrow the bindings but never `move` (`E0313`), and it may read but not write
or `&mut`-borrow a `&mut` value being matched (`E0202`): when it fails, the next arm still sees the whole
value.

A range pattern accepts literal bounds or named scalar constants:

```agni run expect-exit=42
module enums::named_bound;

const LIMIT: i32 = 10;

fn main(): i32 {
    let x = 2;
    return match x { 1..=LIMIT => 42, _ => 0, };
}
```

The `|` separator combines multiple patterns in a `match` arm or `if let` pattern (`.red | .blue => ...`). Combined branches that bind variables must bind the same names with compatible types.

```agni run expect-exit=42
module enums::combined_variants;

enum Color { red, green, blue, }

fn score(c: Color): i32 {
    return match c {
        .red | .blue => 42,
        .green => 0,
    };
}

fn main(): i32 {
    let x: Color = .red;
    return score(x);
}
```

**Not yet (E0003)** Slice patterns cannot bind elements in a `match` arm.

```agni expect-error=E0003
module enums::slice_pattern;

fn head(xs: Slice<i32>): i32 {
    return match xs { [x] => x, _ => 0, };
}

fn main() {}
```

## Language mode 2026

When using `language = "2026"` (the default mode), enum paths and conformances follow the 2026 rules.
See the OO syntax migration guide (`docs/migration/oo-syntax.md`) for the full rewrite table and
migration command.

```agni ignore
module enums::mode_2026;

interface Describe {
    fn tag(): i32;
}

enum Event: Describe {
    quit,
    resize { width: i32, height: i32 },
}

fn Event.tag(): i32 => match self {
    .quit => 0,
    .resize { width, height } => *width + *height,
};

enum Code: u16 impl Describe {
    ok = 0,
    failed = 1,
}

fn Code.tag(): i32 => self.raw() as i32;

c enum Color: u32 impl Describe {
    red = 1,
    blue = 2,
}

fn Color.tag(): i32 => self.raw() as i32;

fn main(): i32 {
    let event = Event::resize { width: 20, height: 22 };
    let code = Code::ok;
    let color = Color::red;
    return event.tag() + code.tag() + color.tag() - 1;
}
```

- **Type-qualified variant access uses `::`.** Write `Event::resize { width: 20, height: 22 }` instead
  of `Event.resize { ... }`. Contextual `.resize { ... }` still works when the enum type is expected.
- **Direct enum conformances use `:`.** Unbacked native enums declare conformances directly on the
  header: `enum E: I { ... }` (and `enum E: unsafe I { ... }` for an `unsafe interface`).
- **Backed native enums keep `impl`.** Because `:` already introduces the backing integer type, write
  `enum Code: u16 impl I { ... }`.
- **C enums keep `impl`.** Likewise, C-representation enums declare conformances with `impl`:
  `c enum Color: u32 impl I { ... }`.

## Why this design

- **`T?` as a built-in wrapper with implicit `T -> T?` promotion.** Writing `return { points: 42 };` in a
  `Score?` function avoids wrapping every return in `Some(...)`, while still forcing callers to unwrap `T?`
  before using it as `T` (`E0102`).
- **Exhaustive `match` (`E0310`) without silent fallthrough.** Unlike C `switch` (which silently falls
  through without `break` and accepts missing cases), Agni executes only the matched arm and fails
  compilation if a new variant is added later without updating every `match`.
- **Non-overlapping integer/`char` patterns (`E0311`).** Forbidding overlapping numeric ranges lets the
  compiler dispatch arms in any order (jump tables or binary search) without changing program behavior.
- **Explicit `match move` for owning enums.** Prevents accidental partial destruction of move-only
  payloads while still allowing read-only matching through `&Enum`.
- **No moves inside `match` guards (`E0313`).** If a guard evaluates to `false`, execution falls through
  to the remaining arms; forbidding moves inside guards guarantees no variable is half-consumed before
  later arms or outer code run.

## Coming from C, C++, and Rust

| Concept | C / C++ | Rust | Agni |
|---|---|---|---|
| Nullable value | `T*` (`NULL`) / `std::optional<T>` | `Option<T>` (`Some(x)` / `None`) | `T?` (`x` promotes to `T?`; `null`) |
| Fallback operator | `opt.value_or(d)` | `opt.unwrap_or(d)` / `unwrap_or_else` | `opt ?? d` (short-circuiting, right-assoc.) |
| Tagged union | `enum` + `union` / `std::variant` | `enum` (tuple or struct variants) | `enum` (bare or `{ field: Type }` variants) |
| Branching / destructuring | `switch` / `std::visit` | `match` / `if let` | `match` / `if let` (exhaustive, no fallthrough) |
| Move scrutinee | `std::move` | `match val` moves by default | `match val` copies; `match move val` moves |
| Variant shorthand | C++20 `using enum E;` | Full `E::V` (or `use E::*;`) | `.variant` inferred when type is known |

## Watch-outs

- **Guarded arms never satisfy exhaustiveness, and `E0313` bans moving *any* local inside a guard.** Even
  moving an unrelated owned variable inside a guard expression triggers `E0313`, and mutating a matched
  `&mut` scrutinee inside a guard triggers `E0202` because the guard holds a shared loan on it:

```agni expect-error=E0313
module enums::guard_move_unrelated;

import std::string::String;

fn take(s: String): bool => s.len() > 0;

fn main(): i32 {
    let label = String::from("hi");
    let x = 1;
    return match x {
        1 if take(move label) => 1,
        _ => 0,
    };
}
```

- **Omitting or `_`-binding a `Result` or `linear` payload field is rejected (`E0301`, `E0208`).**
  Ignoring a variant payload field with `.has {}` or `.has { r: _ }` only works for ordinary values; if
  the omitted field holds a `Result` or a `linear` value, you must bind and handle it:

```agni expect-error=E0301
module enums::match_omit_result;

enum ErrKind { bad }
enum Boxed { has { r: Result<i32, ErrKind> }, empty }

fn main(): i32 {
    let b = Boxed::has { r: ok(1) };
    return match b {
        .has {} => 1,
        .empty => 0,
    };
}
```

- **`if` expression arms vs. value `match` block arms.** An `if` expression arm (`let x = if cond { break; } else { 1 };`)
  lifts to statement form and allows `break`, `continue`, and nested control flow, whereas a block arm in
  a value-producing `match` only allows straight-line statements ending in `return` or a panic (`E0901`).
- **`|` patterns must bind identical names and types (`E0102`).** In `.a { x } | .b { x }`, both variants
  must bind `x` with the exact same type.
- **`char` exhaustiveness skips surrogates.** Covering `'\\u{0}'..='\\u{D7FF}'` and `'\\u{E000}'..='\\u{10FFFF}'`
  satisfies `E0310` without `_`, because surrogate code points are not valid `char` values.
