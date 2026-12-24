# A tour of Agni

This chapter walks through one small program end to end. If you know C, C++ or Rust, most of it will look
familiar; the differences that matter are called out as they come up.

## Mental model

If this is your first compiled systems language, think of a program as a set of named **modules** made of
**functions** and **data**:

- **Every value has a fixed type** known before the program runs (`i32` for a 32-bit signed integer, `bool`
  for `true`/`false`). The compiler checks that operations match those types so nonsense like adding a
  boolean to a number never reaches the CPU.
- **Bindings are boxes with rules.** `let` creates a name whose value cannot be reassigned; `var` creates a
  mutable box you can update. Neither can ever exist uninitialized: every box holds a valid value from the
  moment it is created.
- **Statements do things; expressions compute values.** `return 1;` or `while (...) { ... }` are statements
  (ending in `;` or a block). `a + b` or `if cond { 1 } else { 2 }` are expressions that evaluate to a value.
- **Runtime bugs trap cleanly.** Dividing by zero or overflowing a signed or unsigned integer stops the
  program immediately with a clear `P000N` error line instead of corrupting memory or wrapping silently.

## A whole program

```agni run expect-exit=30
module tour::sum;

// Sum of the even numbers below a limit.
fn sum_even(limit: i32): i32 {
    var total = 0;
    for (var i = 0; i < limit; i += 1) {
        if (i % 2 == 0) {
            total += i;
        }
    }
    return total;
}

fn main(): i32 {
    return sum_even(11);
}
```

Line by line:

- `module tour::sum;` names the module. Every file starts with one. Paths use `::`, and `.` is only member
  access (chapter 10 covers modules).
- `fn name(param: Type): Result { ... }` declares a function. Parameter and return types are always written;
  leaving out the return type means `void`, never "inferred".
- `var total = 0;` declares a mutable local. The type comes from the initializer (`i32` for an integer
  literal with nothing else to go on).
- `for (init; condition; step) { ... }` is the C loop. The parentheses are required, and so are the braces.
- `main(): i32` returns the process exit code; any integer type works (`main(): i64`, `main(): u8`), the
  OS keeps the low bits. A `fn main()` with no result exits with 0.
- `//` starts a line comment.

Save the program as `sum.agni` and run `agni run sum.agni`. In a package, use `agni run` (chapter 2). The exit
code is 30 here, which is also how this manual checks the example.

## `let` and `var`

`let` binds a value once. `var` allows reassignment. Assigning to a `let` binding is an error:

```agni expect-error=E0104
module tour::immutable;

fn main(): i32 {
    let count = 1;
    count = 2;
    return count;
}
```

`E0104` is the diagnostic code. Every compiler error has a stable code like this; chapter 13 lists them.
Types on locals are optional when there is an initializer (`let count: i32 = 1;` is the explicit form).
There is no uninitialized local and no implicit zero value.

Leaving off the initializer is rejected (`E0901`):

```agni expect-error=E0901
module tour::uninitialized;

fn main(): i32 {
    let count: i32;
    return 0;
}
```

### Shadowing vs. redeclaration

Two bindings with the same name in the **same** block are a duplicate-name error (`E0101`), even with
`let`. An inner `{ ... }` block creates a nested scope and *can* shadow an outer binding without modifying it:

```agni expect-error=E0101
module tour::same_block_shadow;

fn main(): i32 {
    let x = 1;
    let x = 2;
    return x;
}
```

```agni run expect-exit=1
module tour::inner_block_shadow;

fn main(): i32 {
    let x = 1;
    {
        let x = 2;
        if (x != 2) {
            return 99;
        }
    }
    return x;
}
```

## Control flow

`if` / `else if` / `else`, `while`, `for`, `break`, `continue` and `return` work as in C, with two rules:
the condition sits in parentheses, and every body is a braced block.

```agni run expect-exit=3
module tour::control;

fn sign(value: i32): i32 {
    if (value < 0) {
        return -1;
    } else if (value == 0) {
        return 0;
    } else {
        return 1;
    }
}

fn main(): i32 {
    var steps = 0;
    while (true) {
        steps += 1;
        if (steps == 2) {
            continue;
        }
        if (steps >= 4) {
            break;
        }
    }
    return steps + sign(-7);
}
```

Where a value is expected, `if` is an expression: `if condition { a } else { b }`. Each arm is a
block that ends in its value, written without a `;`. Straight-line statements may come first, and an
arm may also leave with `return`. The `else` is required, `else if` chains, and both arms need one
type. Only `if` expression arms end in a value like this. Function bodies still `return`, and an
`if` at the start of a statement is the statement form above:

```agni run expect-exit=8
module tour::if_value;

fn sign(value: i32): i32 {
    return if value < 0 { -1 } else if value == 0 { 0 } else { 1 };
}

fn cost(items: i32, member: bool): i32 {
    let base = if member {
        let discount = items / 2;
        items - discount
    } else {
        items
    };
    return base + if items > 5 { 0 } else { 2 };
}

fn main(): i32 {
    return cost(6, true) + cost(4, false) + sign(-7) + sign(0);
}
```

`if let name = optional { a } else { b }` is an expression too, binding the payload in the first
arm. Simple `if let name = opt { a } else { b }` evaluates inline as a value expression unless an
arm runs statements, jumps, or awaits. An arm may also run loops or `if` statements before its
value, or leave with `break` / `continue`; such an `if` runs before the rest of its statement, so
inside a larger expression only constants and immutable locals may come before it (`f(n, if ..)`,
`1 + if ..`); otherwise bind it with `let` first. Note that `if (cond)` and `if let name = ..`
drop condition/scrutinee temporaries before entering either arm (unlike `match` and
`if let .variant = ..`; see chapter 8):

```agni run expect-exit=9
module tour::if_flow;

fn first_even(values: Slice<i32>): i32 {
    for (v in values) {
        let even = if *v % 2 == 0 { *v } else { continue; };
        return even;
    }
    return -1;
}

fn doubled(score: i32?): i32 {
    return if let s = score { s * 2 } else { 0 };
}

fn main(): i32 {
    let values: i32[3] = [3, 4, 5];
    return first_even(&values) + doubled(2) + doubled(null) + 1;
}
```

A label names a loop, so a nested loop can leave it or start its next iteration directly:
`name: while (...)` or `name: for (...)`, then `break name;` / `continue name;`. Every scope the jump
leaves is cleaned up on the way out (`defer`s and destructors, innermost first), as for a plain
`break`:

```agni run expect-exit=7
module tour::labels;

fn main(): i32 {
    var found = 0;
    rows: for (var row = 0; row < 4; row += 1) {
        for (var column = 0; column < 4; column += 1) {
            if (column > row) {
                continue rows;
            }
            if (row * column == 6) {
                found = row + column + 2;
                break rows;
            }
        }
    }
    return found;
}
```

Labels go on `while` and `for` only (`E0913`). A `break` / `continue` naming no enclosing loop is
`E0910`, a label reusing an enclosing loop's label is `E0911`, and a label nothing names is
`E0912`:

```agni expect-error=E0912
module tour::unused_label;

fn main() {
    outer: while (false) {
    }
}
```

A condition must be a `bool`. There is no integer truthiness, so `if (count)` is rejected; write
`if (count != 0)`:

```agni expect-error=E0102
module tour::truthiness;

fn main(): i32 {
    let count = 1;
    if (count) {
        return 1;
    }
    return 0;
}
```

A function whose result is `never` does not return. A call to it ends the path like a
`while (true)` without `break`, so a function needing a value has no missing `return` after it,
and nothing after the call (cleanup included) runs:

```agni
module tour::never_result;

fn stop(): never {
    while (true) {
    }
}

fn checked(value: i32): i32 {
    if (value >= 0) {
        return value;
    }
    stop();
}

fn main(): i32 {
    return checked(0);
}
```

`never` is only a result type (not a parameter, field or local). A `never` body that can reach
its end or a `return` is `E0815`:

```agni expect-error=E0815
module tour::never_returns;

fn stop(flag: bool): never {
    if (flag) {
        while (true) {
        }
    }
}

fn main() {
}
```

Use `for (value in items)` to visit a list. The loop borrows each element.
Chapter 11 covers [ranges and views](11-arrays-views.md#loops-over-ranges-and-views).

```agni run expect-exit=42
module tour::list_loop;

import std::collection::ArrayList;

fn main(): i32 {
    var items = ArrayList<i32>::new();
    items.push(40);
    items.push(2);
    var total = 0;
    for (value in items) {
        total += *value;
    }
    return total;
}
```

## Constants

Module-level constants need a type and a constant initializer. They are private to the module unless marked
`pub`.

```agni run expect-exit=12
module tour::constants;

const WIDTH: i32 = 4;
const HEIGHT: i32 = 3;

fn main(): i32 {
    return WIDTH * HEIGHT;
}
```

A constant can also be an array or struct literal whose elements are constants (`[0.0; 4]`,
`Vec2 { x: 1.0, y: HALF }`) or the `null` of an optional type (`target: Key? = null`), and so can
a field default. Each use is a fresh copy of the value, so
a constant can be named before its declaration and cannot be written to:

```agni run expect-exit=7
module tour::composite;

struct Vec2 {
    x: f32;
    y: f32;
}
struct Brush {
    color: f32[4] = [1.0; 4];
    tip: Vec2 = TIP;
    size: i32 = 3;
}
const HALF: f32 = 0.5;
const TIP: Vec2 = Vec2 { x: 1.0, y: HALF };
const STEPS: i32[3] = [1, 2, 4];

fn main(): i32 {
    let brush = Brush {};
    if (brush.color[3] != 1.0 || brush.tip.y != 0.5) {
        return 1;
    }
    return brush.size + STEPS[2];
}
```

**Not yet (E0901)** A constant array element cannot call a user-defined function.
Use a constant expression for each element.

```agni expect-error=E0901
module tour::constant_call;

fn two(): i32 { return 2; }
const STEPS: i32[2] = [1, two()];
```

## Arithmetic is checked

Integer arithmetic never wraps silently. An overflow, a division by zero, an out-of-range shift or a cast
that does not fit stops the program with a panic line on stderr (`file:line:col: P0001: integer overflow`)
and exit code 3:

```agni run expect-panic="integer overflow"
module tour::overflow;

fn next(value: u8): u8 {
    return value + 1;
}

fn main() {
    let value = next(255);
}
```

When the compiler can see the overflow, it is an error at compile time instead (`E0501`). Chapter 3 has the
full rules.

## Why this design

- **Explicit function signatures, local type inference.** Requiring parameter and return types on `fn`
  declarations keeps module boundaries self-documenting, speeds up incremental compilation, and anchors
  error messages at the function where a mismatch begins. Inside bodies, `let x = ...` infers locally.
- **No implicit zeroing or uninitialized locals.** A forgotten initializer cannot silently read `0` or stale
  stack bytes. Every binding starts with a deliberate value.
- **`let` by default, `var` when mutating.** Making immutability the shorter keyword nudges code toward
  read-only data, which also reduces borrow conflicts later (chapter 6).
- **Checked arithmetic in debug and release builds.** Silent integer wrap and C-style signed overflow UB
  cause security bugs and subtle numeric errors; trapping on overflow makes failures immediate and
  diagnosable.
- **No integer truthiness.** Requiring an explicit `!= 0` prevents assignment-in-condition typos and makes
  boolean intent unmistakable.
- **Strict `::` vs `.` separation.** `::` always walks module paths and `.` always accesses members or
  associated items, so readers never have to guess whether `a.b` is a namespace or a field.

## Coming from C, C++, and Rust

| Concept | C / C++ | Rust | Agni |
|---|---|---|---|
| Immutable / mutable local | `const T x` / `T x` (uninit allowed) | `let x` / `let mut x` (init before read) | `let x = ...` / `var x = ...` (init required at declaration) |
| Same-block redeclaration | Error (redefinition) | Allowed (`let x = ...; let x = ...;`) | `E0101` in same block; allowed in inner `{ ... }` |
| `if` statement syntax | `if (cond) stmt` (braces optional) | `if cond { ... }` (parens discouraged) | `if (cond) { ... }` (parens and braces required) |
| `if` expression syntax | `cond ? a : b` | `if cond { a } else { b }` | `if cond { a } else { b }` (no parens around `cond`) |
| Truthiness | `if (n)` / `if (ptr)` allowed | `bool` only | `bool` only (`E0102` otherwise) |
| Signed overflow | UB (C/C++) | Panic in debug, wrap in release | Panic `P0001` in both debug and release (`E0501` if constant) |
| Unsigned overflow | Wraps modulo $2^n$ | Panic in debug, wrap in release | Panic `P0001` in both debug and release (`+%` to wrap) |
| Non-returning function | `[[noreturn]]` / `_Noreturn` | `-> !` | `: never` (result position only; `E0815` if it can return) |
| Module path vs member | `ns::fn()` vs `obj.m()` | `mod::fn()` vs `obj.m()` / `T::new()` | `mod::fn()` vs `obj.m()` / `T.new()` (dot for type members too) |

## Watch-outs

- **`main` signature is strict (`E0107`).** The entry point must be `fn main()` or `fn main(): <int_type>`
  with zero parameters. Returning a non-integer or taking parameters is rejected at compile time.
- **All-leaving `if` expressions need a type context (`E0102`).** If every arm of an `if` expression exits
  with `return`, `break`, or a panic, the `if` has no value type unless an expected type is present (e.g. a
  typed binding). Otherwise, write an `if (...) { ... } else { ... }` statement instead:

```agni expect-error=E0102
module tour::if_all_leave;

fn pick(flag: bool): i32 {
    let x = if flag { return 1; } else { return 2; };
    return x;
}

fn main() {}
```

- **Order restriction on statement-form `if` expressions (`E0901`).** An `if` expression that contains
  statements or `if let` lifts ahead of its enclosing statement so control flow stays linear. Only constants
  and immutable `let` bindings may appear to its left in the same expression; bind mutable subexpressions
  with `let` beforehand.
- **Unused or shadowed loop labels are errors (`E0912`, `E0911`).** Unlike C/Rust warnings, an unused
  loop label fails compilation with `E0912`, and reusing an outer loop's label inside a nested loop fails
  with `E0911`.
- **Counting `for` loops trigger `--lint` (`W0920`).** A C-style `for (var i = 0; i < n; i += 1)` works,
  but `agni check FILE.agni --lint` suggests `for (i in 0..n)` when the step and bounds match a simple range.

## Where to go next

- [Chapter 2](02-toolchain.md) shows how to set up an Agni project.
- Chapter 3 covers the scalar types and conversions.
- Structs, ownership and borrowing (chapters 4-6) are where Agni differs most from C.
