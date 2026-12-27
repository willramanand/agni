# 2. Values and Types

Programs store information in named bindings and transform it with operations. If a language lets you
accidentally add a word to a number, or silently overflow a counter back to zero, bugs hide until
users hit them.

Agni prevents both mistakes: **every value has a fixed type** known at compile time, and **math is
checked by default**.

## `let` vs `var` (and `const`)

Most values in a program never need to change after you compute them. Making immutability the default
makes code easier to read: when you see `let`, you know its value stays put. When you genuinely need
to update a value, reach for `var`.

- `let` creates an **immutable** binding (assigned once).
- `var` creates a **mutable** binding (can be reassigned).
- `const` defines a **compile-time constant** (usable at module scope or inside functions).

```agni run expect-output
module tour::bindings;

import std::io;

const MAX_LEVEL: i32 = 100;

fn main() fails io::IoError {
    let name = "Mira";
    var score = 10;
    score += 5;
    try io::println($"{name}: {score}/{MAX_LEVEL}");
    return ok();
}
```

```output
Mira: 15/100
```

Trying to reassign a `let` binding is caught immediately by the compiler (`E0104`):

```agni expect-error=E0104
module tour::immutable_err;

fn main(): i32 {
    let coins = 10;
    coins = 20;
    return coins;
}
```

Also, Agni never lets you leave a binding uninitialized — every `let` and `var` must start with a
valid value.

## Common built-in types

| Category | Types | Everyday use |
|---|---|---|
| Signed integers | `i8`, `i16`, `i32`, `i64`, `i128`, `isize` | Counts that may go negative (`i32` is the default for literals) |
| Unsigned integers | `u8`, `u16`, `u32`, `u64`, `u128`, `usize` | Non-negative numbers, bytes (`u8`), sizes/indices (`usize`) |
| Floating-point | `f32`, `f64` | Decimals and measurements (`f64` is the default for literals) |
| Booleans | `bool` | `true` or `false` (never interchangeable with numbers) |
| Characters | `char` | One Unicode scalar value like `'A'` or `'★'` |

You can add underscores to large numbers (`1_000_000`) and write hex (`0xFF`) or binary (`0b1010`).

```agni run expect-output
module tour::scalars;

import std::io;

fn main() fails io::IoError {
    let count: i32 = -42;
    let bytes: u64 = 1_024;
    let index: usize = 3;
    let pi: f64 = 3.14159;
    let ready: bool = true;
    let grade: char = 'A';
    try io::println($"count={count} bytes={bytes} index={index} pi={pi:F2} ready={ready} grade={grade}");
    return ok();
}
```

```output
count=-42 bytes=1024 index=3 pi=3.14 ready=true grade=A
```

Notice `char` uses single quotes (`'A'`) and holds one Unicode scalar, whereas `"A"` is a string
view.

## Checked arithmetic (and wrapping math)

An integer type has a fixed box size. For example, a `u8` holds numbers from `0` to `255`.
In languages like C, going past `255` either wraps silently or triggers undefined behavior.
In Agni, ordinary `+`, `-`, and `*` are **checked**: overflowing stops the program cleanly with a
runtime panic (`P0001: integer overflow`) instead of corrupting your data.

```agni run expect-panic="integer overflow"
module tour::overflow;

fn add_one(x: u8): u8 {
    return x + 1;
}

fn main() {
    let bad = add_one(255);
    discard bad;
}
```

Sometimes wrap-around math is genuinely what you want — for example, in hash functions, checksums,
or byte counters. Agni gives you explicit wrapping operators: `+%`, `-%`, and `*%` (and compound
forms `+%=`, `-%=`, `*%=`):

```agni run expect-output
module tour::wrapping;

import std::io;

fn main() fails io::IoError {
    let byte: u8 = 250;
    let wrapped = byte +% 10;
    try io::println($"250 +% 10 = {wrapped}");
    return ok();
}
```

```output
250 +% 10 = 4
```

Writing `+%` tells every future reader "yes, wrapping here is intentional!"

## Explicit casts with `as`

Converting a smaller type to a larger one that can hold every possible value (like `i32` to `i64`)
happens automatically because no information can be lost.

Whenever a conversion could **lose information or change sign** (`i64` to `i32`, `i32` to `u32`,
`f64` to `i32`, etc.), Agni requires an explicit `as` cast — and checks it at runtime (`P0004` if
the value is out of range):

```agni run expect-output
module tour::casts;

import std::io;

fn main() fails io::IoError {
    let small: i32 = 7;
    let wide: i64 = small;       // widening: automatic
    let narrowed: u8 = wide as u8; // narrowing: explicit and range-checked
    let ratio: f64 = (small as f64) / 2.0;
    try io::println($"wide={wide} narrowed={narrowed} ratio={ratio}");
    return ok();
}
```

```output
wide=7 narrowed=7 ratio=3.5
```

Forgetting `as` on a narrowing conversion is a compile error (`E0102`):

```agni expect-error=E0102
module tour::narrow_err;

fn main(): i32 {
    let big: i64 = 42;
    let small: i32 = big;
    return small;
}
```

## String interpolation with `$"..."`

Rather than manually converting numbers to text and gluing strings together, Agni lets you embed
expressions directly inside `$"..."` literals. The compiler checks every hole and format specifier
at build time — and `io::println($"...")` formats straight into the output buffer without extra
heap allocations!

```agni run expect-output
module tour::interp;

import std::io;

fn main() fails io::IoError {
    let items: i32 = 3;
    let price: f64 = 4.5;
    let code: u16 = 0x2A;
    try io::println($"Total for {items} items: {items as f64 * price:F2}");
    try io::println($"Hex: {code:X4}, decimal: {code}");
    return ok();
}
```

```output
Total for 3 items: 13.50
Hex: 002A, decimal: 42
```

Handy format specifiers:
- `{x:X4}` / `{x:x4}` — uppercase / lowercase hexadecimal, at least 4 digits
- `{x:B8}` — binary, at least 8 digits
- `{f:F2}` — floating-point with exactly 2 digits after the decimal point
- `{s,8}` / `{s,-8}` — right- / left-align to at least 8 characters

## Key takeaways

- Prefer `let` by default; use `var` when a binding changes and `const` for compile-time constants.
- Choose integer widths intentionally (`i32`, `u64`, `usize`, etc.). Plain `bool` is never a number.
- Ordinary math checks for overflow; use `+%`, `-%`, `*%` when wrap-around is desired.
- Widening is automatic; narrowing or sign changes require `as` and are range-checked.
- `$"..."` interpolates values cleanly and safely right inside `io::println` (and `String::format`).

## Try it

1. Declare `var temp: i32 = 20;` and convert it to Fahrenheit (`temp * 9 / 5 + 32`), printing both.
2. Compute `255u8 +% 1` vs `255u8 + 1` to see the difference between wrapping and checked math.
3. Print `42` in decimal, hex (`:X4`), and binary (`:B8`) using one `$"..."` line.

## Go deeper

- [Manual Ch. 3: Types and numeric checks](../manual/03-types.md)
- [Manual Ch. 29: Formatting text (`$"..."` and `std::fmt`)](../manual/29-formatting.md)
