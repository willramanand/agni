# 7. Errors

Real programs hit failures: missing files, bad user input, closed sockets, invalid numbers. Some
languages throw invisible exceptions that jump randomly up the call stack; others return magic values
like `-1` that are easy to forget to check.

Agni makes failure **visible right in the function signature** using `fails E`, and makes handling
it effortless with prefix `try`.

## Declaring fallible functions: `fails E`, `ok()`, and `err()`

When a function can fail with error type `E`, write `fails E` after its return type:

- `return ok(value);` returns a successful result.
- `return err(error);` returns a failure.
- For a void function (`fn save() fails IoError`), write `return ok();` on success.

```agni run expect-output
module tour::errors_basics;

import std::io;

enum MathError {
    div_by_zero,
}

fn divide(a: i32, b: i32): i32 fails MathError {
    if (b == 0) {
        return err(.div_by_zero);
    }
    return ok(a / b);
}

fn main() fails io::IoError {
    let good = match divide(20, 4) {
        ok(v) => v,
        err(_) => -1,
    };
    let bad = match divide(20, 0) {
        ok(v) => v,
        err(_) => -1,
    };
    try io::println($"good={good} bad={bad}");
    return ok();
}
```

```output
good=5 bad=-1
```

You can never accidentally ignore a fallible result — Agni requires you to handle it with `match`,
`try`, or explicit `discard`.

## Propagating errors with `try`

Most functions don't want to handle every error on the spot — they want to pass it up to their caller
and keep the happy path clean. Agni uses prefix **`try`** (not postfix `?`):

```agni run expect-output
module tour::errors_try;

import std::io;

enum ParseError {
    empty,
    too_big,
}

fn parse_digit(c: char): i32 fails ParseError {
    if (c < '0' || c > '9') {
        return err(.empty);
    }
    return ok((c as i32) - ('0' as i32));
}

fn parse_pair(a: char, b: char): i32 fails ParseError {
    let tens = try parse_digit(a);
    let ones = try parse_digit(b);
    let value = tens * 10 + ones;
    if (value > 50) {
        return err(.too_big);
    }
    return ok(value);
}

fn main() fails io::IoError {
    let ok_val = match parse_pair('4', '2') {
        ok(v) => v,
        err(_) => -1,
    };
    let err_val = match parse_pair('9', '9') {
        ok(v) => v,
        err(.empty) => -1,
        err(.too_big) => -2,
    };
    try io::println($"ok={ok_val} err={err_val}");
    return ok();
}
```

```output
ok=42 err=-2
```

Notice there is no hidden magic: every single place where a function can exit early with an error
has the clear word `try` right in front of it.

## Combining error types with `wraps`

Suppose `load_config` calls both a parser (failing with `ParseError`) and a validator (failing with
`CheckError`). You can define a unified error enum where variants **`wraps`** the inner error types.
Then `try` automatically wraps the inner error into the outer enum — one clean step, zero boilerplate!

```agni run expect-output
module tour::errors_wraps;

import std::io;

enum ParseError {
    bad_syntax,
}

enum CheckError {
    out_of_range,
}

enum ConfigError {
    parse wraps ParseError,
    check wraps CheckError,
}

fn parse(n: i32): i32 fails ParseError {
    if (n < 0) {
        return err(.bad_syntax);
    }
    return ok(n);
}

fn check(n: i32): i32 fails CheckError {
    if (n > 100) {
        return err(.out_of_range);
    }
    return ok(n);
}

fn load(n: i32): i32 fails ConfigError {
    let parsed = try parse(n); // ParseError -> ConfigError::parse
    let valid = try check(parsed); // CheckError -> ConfigError::check
    return ok(valid);
}

fn report(n: i32): i32 {
    return match load(n) {
        ok(v) => v,
        err(.parse { cause: _ }) => -1,
        err(.check { cause: _ }) => -2,
    };
}

fn main() fails io::IoError {
    try io::println($"42->{report(42)} -5->{report(-5)} 200->{report(200)}");
    return ok();
}
```

```output
42->42 -5->-1 200->-2
```

## `Result<T, E>` combinators (`std::result`)

Behind the scenes, `fn f(): T fails E` returns `Result<T, E>`. After `import std::result;`, you can
use handy helper methods like `.unwrap_or(...)`, `.is_ok()`, `.map(...)`, `.map_err(...)`, and
`.and_then(...)` for concise transformations:

```agni run expect-output
module tour::result_combinators;

import std::io;
import std::result;

enum Err {
    bad,
}

fn fetch(good: bool): i32 fails Err {
    if (good) {
        return ok(21);
    }
    return err(.bad);
}

fn main() fails io::IoError {
    let doubled = fetch(true).map(fn(x: i32): i32 => x * 2).unwrap_or(0);
    let fallback = fetch(false).unwrap_or(99);
    try io::println($"doubled={doubled} fallback={fallback}");
    return ok();
}
```

```output
doubled=42 fallback=99
```

## Choosing `T?` vs `fails E`

Use this quick rule of thumb:

| Situation | Reach for | Example |
|---|---|---|
| "Not found" / optional value where absence is normal and needs no reason | **`T?`** | `list.pop(): T?`, `map.get(&k): &V?` |
| Failure with a *reason* the caller may want to inspect, log, or report | **`fails E`** | File open, parsing, network I/O |
| Bug that violates a contract (e.g. `1 / 0`, out-of-bounds index) | **Panic** | Checked math, slice indexing |

## Key takeaways

- Declare fallible functions with `fails E`; return `ok(v)` or `err(e)`.
- Use prefix `try` (not postfix `?`) to unwrap or propagate errors early.
- Use `variant wraps InnerError` on an outer error enum so `try` converts automatically.
- `import std::result;` unlocks `.map(...)`, `.map_err(...)`, `.and_then(...)`, and `.unwrap_or(...)`.
- Choose `T?` when absence has no error story; choose `fails E` when *why* it failed matters.

## Try it

1. Write `fn safe_sub(a: u32, b: u32): u32 fails UnderflowError` that returns `err(.underflow)` if `b > a`.
2. Chain two calls using `try` inside a caller returning `fails UnderflowError`.
3. Replace a `match` returning a default value with `.unwrap_or(...)` after adding `import std::result;`.

## Go deeper

- [Manual Ch. 9: Errors (`fails` and `try`)](../manual/09-errors.md)
- [Manual Ch. 20: Custom error descriptions (`fmt::Describe`)](../manual/20-io.md#common-tasks)
