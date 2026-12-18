# Formatting text: `$".."` holes and `std::fmt`

To reformat source files, see [`agni fmt`](02-toolchain.md#agni-fmt).

An interpolated literal `$"..{expr}.."` formats straight into a target: `io::println($"..")` writes to
standard output, `buf.try_write($"..")` into a `std::fmt::Buffer` over caller storage, `s.try_write($"..")`
appends into an existing `std::string::String`, and `String.format($"..")` allocates and returns a new
`String`. For `io::println` and `Buffer`, nothing is allocated and no intermediate string is built: the
compiler lowers each literal piece and each hole to one call on the target, left to right (spec:
`docs/Agni_Language_Spec.md`).

## Mental Model

Think of `$"..."` **not** as a runtime format-string interpreter like `printf`, and **not** as an expression that always allocates a `String`. Instead, it is a compile-time **formatting pipeline** wired into a `std::fmt::Handler`:

1. **Compile-time parsing & validation**: At compile time, the compiler splits `$"prefix {expr,align:spec} suffix"` into alternating literal segments and typed holes, validating every alignment and format specifier against the expression's static type (`E0125` on invalid specifiers, `E0102` on non-formattable types).
2. **Handler desugaring**: Inside a handler call (`io::println`, `buf.try_write`, `s.write` / `s.try_write`, or `String.format`), the compiler lowers the interpolation directly into a sequence of calls (`fmt_begin`, `fmt_literal`, `fmt_signed`/`fmt_unsigned`/`fmt_float`/`fmt_bool`/`fmt_char`/`fmt_text`, `fmt_finish`), streaming directly into the destination (`Buffer`, stdout, or `String`).
3. **`Describe` vs `Display` for custom types**:
   - **`std::fmt::Describe`** (`fn description(self: &Self): StringView`) is for concise text descriptions (like error enums) and works directly inside `$"... {err} ..."`.
   - **`std::fmt::Display`** (`fn fmt(self: &Self, out: &mut Formatter): bool`) streams arbitrarily structured output through a `Formatter` into `buf.try_display(&v)` or `fmt::display_to(&v, &mut sink)` with zero heap allocation.

## Why This Design

- **Compile-time handler lowering vs C `printf` or runtime format parsing**: C `printf` trusts varargs unchecked (undefined behavior on `%s` with an integer). Runtime format-string parsers carry parsing loops and dispatch tables into every binary. Lowering `$"..."` to direct typed calls at compile time catches format mismatches at build time (`E0125`), keeps zero-allocation targets (`Buffer`, `io::println`) genuinely allocation-free, and avoids paying format-string parsing overhead at run time.
- **Strict specifiers with no truncation**: Specifiers are strictly scoped to compatible types (`D`, `X`, `x`, `B` for integers; `F[n]` for floats; alignment `,n` / `,-n` only for `bool`, `char`, and text), and alignment pads with spaces without ever silently truncating longer values—preventing silent data corruption in logs or serialized text.
- **Width-preserving two's complement for signed hex/binary**: Formatting a signed integer with `:X`, `:x`, or `:B` formats the exact two's-complement bits of that integer's own bit width (`-1i8` -> `FF`, `-1i16` -> `FFFF`), avoiding misleading sign extension to 64 bits when inspecting byte/word bitmasks.
- **Left-to-right hole evaluation with atomic `Buffer` rollback**: All holes evaluate once left-to-right before `fmt_finish` settles. If a fixed `Buffer` runs out of space mid-interpolation, `try_write` rewinds `buf.len()` to where it started and returns `FormatOverflow`, preventing half-written records.

## Coming from C / C++ / Rust

| Feature | C (`printf` / `snprintf`) | C++20 (`std::format`) | Rust (`format!` / `write!`) | Agni (`$"..."` + `std::fmt`) |
|---|---|---|---|---|
| Type safety | Unchecked varargs (UB on mismatch) | Compile-time format string check | Compile-time macro check | Compile-time check (`E0125`, `E0102`) |
| Zero-alloc formatting | `snprintf(buf, n, ...)` (truncates) | `std::format_to_n` | `write!(&mut buf, ...)` | `buf.try_write($"...")` (atomic rollback, `FormatOverflow`) |
| String allocation | `asprintf` / manual `malloc` | `std::format(...)` -> `std::string` | `format!(...)` -> `String` | `String.format($"...")` / `s.try_write($"...")` |
| Custom formatting contract | None | `std::formatter<T>` | `Display` / `Debug` | `fmt::Describe` (`$"..."` holes) & `fmt::Display` (`try_display`) |
| Dynamic precision/width | `%*.*f` | `"{:.{}f}"` | `"{:.prec$}"` | `Buffer.write_f64_fixed(v, digits)` / `Formatter` |

## Holes

A hole is `{expr[,alignment][:format]}`. The format is checked at compile time (`E0125`), so a typo
never reaches run time.

| Hole type | Format | Example | Output |
|---|---|---|---|
| integers | `D[n]` decimal (default), `X[n]` / `x[n]` hex, `B[n]` binary; `n` = minimum digits | `{255:X4}` | `00FF` |
| `f64`, `f32` | none = shortest round trip; `F[n]` = fixed, `n` fraction digits (`F` alone = `F2`) | `{x:F3}` | `3.142` |
| `bool` | none | `{ok}` | `true` |
| `char`, `StringView`, `String`, `fmt::Describe` types | none | `{name}` | the text |

User types can also implement `std::fmt::Display` (`fn fmt(self: &Self, out: &mut Formatter): bool`)
to stream directly into a `fmt::Buffer` (`buf.try_display(&v)`) or sink (`fmt::display_to(&v, &mut sink)`).

`,n` pads with spaces to `n` characters, right-aligned; `,-n` left-aligns; nothing is ever truncated.

## Floats

The default float hole prints the shortest text that parses back to the very same value (Ryu): `0.1`
prints `0.1`, not `0.1000000000000000055511151231257827`. An `f32` hole uses the `f32`'s own shortest
digits (`0.1f32` -> `0.1`). Integral values keep a `.0` (`42.0`), large and tiny magnitudes switch to
an exponent (`1e21`, `1e-7`), and `-0.0` keeps its sign.

`F[n]` prints exactly `n` fraction digits, rounded half to even on the value's exact binary expansion,
the result C `printf("%.3f")`, Rust `{:.3}` and Python `format(x, ".3f")` give. Values that look like a
tie usually are not one: `2.675` is stored as 2.67499999.., so `{2.675:F2}` is `2.67`. True ties go to
the even digit: `{0.125:F2}` is `0.12`, `{2.5:F0}` is `2`. A negative value keeps its `-` when it
rounds to zero (`-0.001` -> `-0.00`).

Non-finite values print `NaN`, `Infinity` and `-Infinity` (with or without `F`).

```agni run expect-output
module formatting::floats;

import std::io;

fn main(): i32 fails io::IoError {
    let x: f64 = 3.14159;
    let speed: f32 = 0.1;
    try io::println($"{x} {x:F2} [{x,8:F1}] [{x,-6:F0}]");
    try io::println($"{speed} {speed:F9} {2.675:F2} {0.125:F2} {-0.001:F2}");
    return ok(0);
}
```

```output
3.14159 3.14 [     3.1] [3     ]
0.1 0.100000001 2.67 0.12 -0.00
```

**Not yet (E0901)** Scientific notation with uppercase `E` is unavailable.
Omit the specifier for the shortest representation.

```agni expect-error=E0901
module formatting::exponent_upper;

import std::io;

fn main() fails io::IoError {
    try io::println($"{3.14:E}");
}
```

**Not yet (E0901)** Lowercase `e` is also unavailable.

```agni expect-error=E0901
module formatting::exponent_lower;

import std::io;

fn main() fails io::IoError {
    try io::println($"{3.14:e}");
}
```

**Not yet (E0901)** The general format specifier `G` is unavailable.

```agni expect-error=E0901
module formatting::general;

import std::io;

fn main() fails io::IoError {
    try io::println($"{3.14:G}");
}
```

## `std::fmt::Buffer`

`Buffer.over(&mut storage)` formats into a fixed byte array: `try_write($"..")` appends a whole
interpolation or, when it does not fit, nothing (it fails `FormatOverflow` and the buffer is as before).
Every hole still runs exactly once. For a value in a variable precision, the method forms take the
digits at run time:

| Method | Writes |
|---|---|
| `write_bytes(bytes)` | raw bytes (all-or-nothing, `FormatOverflow`); `Buffer` also implements `io::Write` |
| `write_f64(v)` / `write_f32(v)` | shortest round-trip text, like `{v}` |
| `write_f64_fixed(v, digits)` / `write_f32_fixed(v, digits)` | fixed text, like `{v:F<digits>}` |

```agni run expect-exit=42
module formatting::buffer;

import std::fmt::Buffer;
import std::fmt::FormatOverflow;

fn wrote(r: Result<void, FormatOverflow>): bool {
    return match r { ok() => true, err(e) => false, };
}

fn hud(buf: &mut Buffer, fps: f64, digits: u32): bool {
    buf.clear();
    return wrote(buf.try_write($"fps ")) && wrote(buf.write_f64_fixed(fps, digits));
}

fn main(): i32 {
    var storage: u8[16] = [0; 16];
    var buf = Buffer.over(&mut storage);
    if (!hud(&mut buf, 59.94, 1) || buf.len() != 8) {             // "fps 59.9"
        return 1;
    }
    if (hud(&mut buf, 59.94, 20)) {                               // 27 bytes do not fit
        return 2;
    }
    return 42;
}
```

The free functions behind the holes live in `std::string::float`: `format_f64` / `format_f32`
(shortest, finite values) and `format_f64_fixed` / `format_f32_fixed` (`out` holds at least
`fixed_len_bound(digits)` bytes).

## Formatting into a `String`

`String.format($"..")` returns a freshly allocated `String` directly from an interpolated literal, and
`s.try_write($"..")` appends into an existing `String` (`fails AllocError`):

```agni run expect-exit=42
module formatting::string_format;

import std::string::String;

fn main(): i32 {
    let host = "api";
    let port: u16 = 8080;
    let url = String.format($"https://{host}:{port}");
    if (url != "https://api:8080") {
        return 1;
    }
    var out = String.from("addr=");
    match out.try_write($"{url}") {
        ok() => {},
        err(_) => { return 2; },
    }
    if (out != "addr=https://api:8080") {
        return 3;
    }
    return 42;
}
```

## Counter-Intuitive Behavior & Watch-Outs

- **Runtime `$"..."` requires a handler call (`E0901`)**: Writing `let s = $"hi {x}";` directly fails with `E0901`; `$"..."` only folds to a `StringView` on its own when every hole is constant text. For a heap-allocated `String`, call `String.format($"hi {x}")`.
- **`std::fmt::Display` types do not plug directly into `$"..."` holes (`E0102`)**: Interpolation holes accept integers (up to 64-bit; `i128`/`u128` holes are `E0901`), floats, `bool`, `char`, `StringView`, and types implementing `std::fmt::Describe`. Types that implement `std::fmt::Display` instead stream via `buf.try_display(&v)` or `fmt::display_to(&v, &mut sink)`.
- **Putting a numeric specifier on `bool`, `char`, or text is `E0125`**: Only alignment (`,n` / `,-n`) is allowed on `bool`, `char`, `StringView`, `String`, and `Describe` holes; `:D`, `:X`, `:x`, `:B`, and `:F` are restricted to integers (`D`/`X`/`x`/`B`) and floats (`F`).
- **Signed negative integers with `:X` / `:x` / `:B` print unsigned two's-complement bits of their bit width**: `{-1i8:X}` prints `FF` and `{-1i16:x}` prints `ffff`, while `{-1i8:D}` prints `-1`.
- **Every hole evaluates once even when `Buffer` overflows**: Because arguments evaluate before `fmt_finish`, side effects inside holes still execute once if `buf.try_write($"...")` runs out of space; `buf.len()` then rolls back cleanly to its pre-call length.

Signed integers format in two's complement of their own width for `X` / `x` / `B`, and `Display` streams into `Buffer.try_display`:

```agni run expect-output
module formatting::signed_bits_and_display;

import std::fmt::{Buffer, Display, Formatter};
import std::io;
import std::string::StringView;

struct Pair impl Display {
    a: i32;
    b: i32;
}

fn Pair.fmt(self: &Self, out: &mut Formatter): bool {
    return out.write_str("(")
        && out.write_i64(self.a as i64)
        && out.write_str(",")
        && out.write_i64(self.b as i64)
        && out.write_str(")");
}

fn main() fails io::IoError {
    let n: i8 = -1;
    let m: i16 = -1;
    try io::println($"{n:X} {m:x} {n:B} {n:D}");
    var storage: u8[32] = [0; 32];
    var buf = Buffer.over(&mut storage);
    let p = Pair { a: 3, b: 4 };
    match buf.try_display(&p) {
        ok() => {},
        err(_) => { return ok(); },
    }
    unsafe {
        let view = StringView.from_utf8_unchecked(buf.as_bytes());
        try io::println($"{view}");
    }
    return ok();
}
```

```output
FF ffff 11111111 -1
(3,4)
```

Using a `Display`-only type inside `$"{p}"` fails with `E0102`, and using a specifier on `bool` fails with `E0125`:

```agni expect-error=E0102
module formatting::display_not_hole;

import std::fmt::{Display, Formatter};
import std::io;

struct Item impl Display { v: i32; }
fn Item.fmt(self: &Self, out: &mut Formatter): bool {
    return out.write_i64(self.v as i64);
}

fn main() fails io::IoError {
    let it = Item { v: 1 };
    try io::println($"{it}");
}
```

```agni expect-error=E0125
module formatting::spec_on_bool;

import std::io;

fn main() fails io::IoError {
    let b = true;
    try io::println($"{b:D}");
}
```
